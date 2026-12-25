/* Pan Tilt Zoom camera controls
 *
 * Copyright 2020 Grant Likely <grant.likely@secretlab.ca>
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <obs-module.h>
#include <obs.hpp>
#include <util/config-file.h>
#include <util/platform.h>
#include <QMainWindow>
#include <QMenuBar>
#include <QVBoxLayout>
#include <QToolTip>
#include <QWindow>
#include <QResizeEvent>
#include <QDockWidget>
#include <QStylePainter>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QUrl>
#include <QUrlQuery>

#include <qt-wrappers.hpp>
#include "touch-control.hpp"
#include "ui_ptz-controls.h"
#include "ptz-controls.hpp"
#include "ptz-list-model.hpp"
#include "settings.hpp"
#include "ptz-picture.hpp"
#include "color/color-dock.hpp"
#include "color/color-filter.hpp"
#include "framing/framing-controller.hpp"
#include "ptz.h"

const char *ptz_joy_action_axis_names[PTZ_JOY_ACTION_LAST_VALUE] = {"None",
								    "Pan",
								    "Pan (Inverted)",
								    "Tilt",
								    "Tilt (Inverted)",
								    "Zoom",
								    "Zoom (Inverted)",
								    "Focus",
								    "Focus (Inverted)"};

void ptz_load_controls(void)
{
	const auto main_window = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	obs_frontend_push_ui_translation(obs_module_get_string);
	auto *ctrls = new PTZControls(main_window);

	if (!obs_frontend_add_dock_by_id("ptz-hall-dock", obs_module_text("PTZ.Dock.Name"), ctrls))
		blog(LOG_ERROR, "failed to add PTZ controls dock");

	/* The Camera colour dock follows the camera picked in the PTZ dock */
	auto *colour = new ColorDock(main_window);
	QObject::connect(ctrls, &PTZControls::currentDeviceChanged, colour, &ColorDock::setDevice);
	colour->setDevice(ctrls->currentDevice());
	if (!obs_frontend_add_dock_by_id("ptz-hall-colour-dock", obs_module_text("PTZ.Colour.Dock.Name"), colour)) {
		blog(LOG_ERROR, "failed to add Camera colour dock");
		/* Without a dock ColorDock::instance() must be nullptr, so
		 * "Calibrate" falls back to the colour app's page */
		delete colour;
	}

	obs_frontend_pop_ui_translation();
}

PTZControls *PTZControls::instance = NULL;

/**
 * class buttonResizeFilter - Event filter to adjust button minimum height and resize icon
 *
 * This filter will update the minimumHeight property to keep a button square
 * when possible.
 */
class squareResizeFilter : public QObject {
public:
	squareResizeFilter(QObject *parent) : QObject(parent) {}
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		auto obj = qobject_cast<QWidget *>(watched);
		if (!obj || event->type() != QEvent::Resize)
			return false;
		auto resEvent = static_cast<QResizeEvent *>(event);
		obj->setMinimumHeight(resEvent->size().width());
		return true;
	}
};

void PTZControls::autoselectDevice(OBSSource scene)
{
	auto active_src_cb = [](obs_source_t *, obs_source_t *child, void *data) {
		auto index = static_cast<QModelIndex *>(data);
		if (!index->isValid())
			*index = ptzDeviceList.indexFromName(obs_source_get_name(child));
	};
	QModelIndex index = ptzDeviceList.indexFromName(obs_source_get_name(scene));
	if (!index.isValid())
		obs_source_enum_active_sources(scene, active_src_cb, &index);

	if (index.isValid())
		ui->cameraList->setCurrentIndex(index);
}

void PTZControls::onFrontendEvent(enum obs_frontend_event event, void *ptr)
{
	PTZControls *controls = reinterpret_cast<PTZControls *>(ptr);
	controls->handleFrontendEvent(event);
}

void PTZControls::onFrontendSaveEvent(obs_data_t *save_data, bool saving, void *ptr)
{
	/* This plugin's configuration lives in its own file rather than the
	 * scene collection's save_data, so only the "saving" direction is of
	 * interest here; loading still happens once at startup in LoadConfig() */
	Q_UNUSED(save_data);
	if (saving)
		reinterpret_cast<PTZControls *>(ptr)->SaveConfig();
}

void PTZControls::handleFrontendEvent(enum obs_frontend_event event)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
		updateMoveControls();
		break;
	case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STARTING:
	case OBS_FRONTEND_EVENT_RECORDING_STARTING:
		/* Before a meeting: warn if a camera's picture settings have
		 * drifted from what they should be */
		runDriftCheck(true);
		break;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
		if (autoselectEnabled() && !obs_frontend_preview_program_mode_active()) {
			OBSSourceAutoRelease source = obs_frontend_get_current_scene();
			autoselectDevice(source.Get());
		}
		ptzDeviceList.onSceneChanged();
		updateMoveControls();
		break;
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
		if (autoselectEnabled()) {
			OBSSourceAutoRelease source = obs_frontend_get_current_scene();
			autoselectDevice(source.Get());
		}
		updateMoveControls();
		break;
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
		if (autoselectEnabled() && obs_frontend_preview_program_mode_active()) {
			OBSSourceAutoRelease source = obs_frontend_get_current_preview_scene();
			autoselectDevice(source.Get());
		}
		updateMoveControls();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		/* OBS is shutting down. It has already run its own save pass (and
		 * so has called onFrontendSaveEvent()) as part of its shutdown
		 * sequence, so just remove the PTZDevice instances here */
		while (!hotkeys.isEmpty())
			obs_hotkey_unregister(hotkeys.takeFirst());
		obs_frontend_remove_event_callback(onFrontendEvent, this);
		obs_frontend_remove_save_callback(onFrontendSaveEvent, this);
		ptzDeviceList.delete_all();
		break;
	default:
		break;
	}
}

/* Helper funciton for changing currently selected OBS scene */
static void change_current_scene(int delta)
{
	struct obs_frontend_source_list scenes = {0};
	obs_source_t *cur = obs_frontend_preview_program_mode_active() ? obs_frontend_get_current_preview_scene()
								       : obs_frontend_get_current_scene();
	if (!cur)
		return;
	obs_frontend_get_scenes(&scenes);
	size_t start = delta < 0 ? -delta : 0;
	size_t end = scenes.sources.num - (delta > 0 ? delta : 0);
	for (size_t i = start; i < end; i++) {
		if (cur == scenes.sources.array[i]) {
			if (obs_frontend_preview_program_mode_active()) {
				obs_frontend_set_current_preview_scene(scenes.sources.array[i + delta]);
			} else {
				obs_frontend_set_current_scene(scenes.sources.array[i + delta]);
			}
		}
	}
	obs_frontend_source_list_free(&scenes);
	obs_source_release(cur);
}

PTZControls::PTZControls(QWidget *parent) : QFrame(parent), ui(new Ui::PTZControls)
{
	instance = this;
	ui->setupUi(this);

	/* Compatability: Before OBS Studio 31.1.0 the theme had left and right
	 * margins on widgets which mess with the grid layout used by this
	 * plugin. If the version is earlier than 31.1.0 then apply an extra
	 * style sheet to fix */
	if (obs_get_version() < MAKE_SEMANTIC_VERSION(31, 1, 0))
		this->setStyleSheet("margin-left: 0px; margin-right: 0px");

	ui->cameraList->setModel(&ptzDeviceList);
	ui->cameraList->setItemDelegate(new PTZDeviceListDelegate(ui->cameraList));
	connect(&ptzDeviceList, &PTZListModel::dataChanged, this, &PTZControls::updateMoveControls);

	copyActionsDynamicProperties();

	QItemSelectionModel *selectionModel = ui->cameraList->selectionModel();
	connect(selectionModel, &QItemSelectionModel::currentChanged, this, &PTZControls::currentChanged);
	connect(&accel_timer, &QTimer::timeout, this, &PTZControls::accelTimerHandler);
	tap_timer.setSingleShot(true);
	connect(&tap_timer, &QTimer::timeout, this, &PTZControls::tapTimerHandler);

	connect(ui->panTiltTouch, &TouchControl::positionChanged, [this](double p, double t) { setPanTilt(p, t); });

	/* Right-click on the dock's Home button → "Save current position as
	 * Home" (only shown for protocols that override supportsSetHome()).
	 * Single-click still triggers GotoHome; the context menu is purely
	 * additive. */
	ui->panTiltButton_home->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(ui->panTiltButton_home, &QWidget::customContextMenuRequested, this,
		&PTZControls::onHomeButtonContextMenu);

	connect(ui->presetListView->itemDelegate(), &QAbstractItemDelegate::closeEditor, this,
		&PTZControls::createPendingPresetScene);

	joystickSetup();

	/* Hall additions: picture settings button and a one-line notice under
	 * the controls (used to offer Undo after a preset autosave) */
	pictureAction = new QAction(obs_module_text("PTZ.Picture.Button"), this);
	pictureAction->setToolTip(obs_module_text("PTZ.Picture.Button.Tooltip"));
	connect(pictureAction, &QAction::triggered, this,
		[this]() { PTZPictureDialog::showForDevice(currentDevice(), this); });
	ui->ptzToolbar->addAction(pictureAction);
	noticeLabel = new QLabel(this);
	noticeLabel->setWordWrap(true);
	noticeLabel->setTextFormat(Qt::RichText);
	noticeLabel->hide();
	if (layout())
		layout()->addWidget(noticeLabel);
	noticeTimer.setSingleShot(true);
	connect(&noticeTimer, &QTimer::timeout, noticeLabel, &QWidget::hide);
	connect(noticeLabel, &QLabel::linkActivated, this, [this](const QString &link) {
		if (link == "undo" && notice_ptz && notice_preset >= 0)
			notice_ptz->undoAutosave(notice_preset);
		noticeLabel->hide();
	});
	setupFramingUi();

	/* Before LoadConfig(), which returns early when there is no saved config */
	setOperatorMode(true);
	LoadConfig();

	/* Install an event filter to keep buttons square */
	auto filter = new squareResizeFilter(this);
	ui->movementControlsWidget->installEventFilter(filter);
	ui->pantiltStack->installEventFilter(filter);

	obs_frontend_add_event_callback(onFrontendEvent, this);
	obs_frontend_add_save_callback(onFrontendSaveEvent, this);

	hide();

	/* loadHotkey helpers lifted from obs-studio/UI/window-basic-main.cpp */
	auto loadHotkeyData = [&](const char *name) -> OBSData {
		config_t *cfg = obs_frontend_get_profile_config();
		const char *info = config_get_string(cfg, "Hotkeys", name);
		if (!info)
			return {};
		obs_data_t *data = obs_data_create_from_json(info);
		if (!data)
			return {};
		OBSData res = data;
		obs_data_release(data);
		return res;
	};
	auto registerHotkey = [&](const char *name, const char *description, obs_hotkey_func func,
				  void *hotkey_data) -> obs_hotkey_id {
		obs_hotkey_id id;

		id = obs_hotkey_register_frontend(name, description, func, hotkey_data);
		OBSDataArrayAutoRelease array = obs_data_get_array(loadHotkeyData(name), "bindings");
		obs_hotkey_load(id, array);
		hotkeys << id;
		return id;
	};
	auto cb = [](void *button_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		auto *button = static_cast<QToolButton *>(button_data);
		if (pressed)
			button->pressed();
		else
			button->released();
	};
	auto prevcb = [](void *action_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		auto list = static_cast<CircularListView *>(action_data);
		if (pressed)
			list->cursorUp();
	};
	auto nextcb = [](void *action_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		auto list = static_cast<CircularListView *>(action_data);
		if (pressed)
			list->cursorDown();
	};
	auto autofocustogglecb = [](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		PTZControls *ptzctrl = static_cast<PTZControls *>(ptz_data);
		if (pressed)
			ptzctrl->on_focusButton_auto_clicked(!ptzctrl->ui->focusButton_auto->isChecked());
	};
	auto autofocusoncb = [](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		PTZControls *ptzctrl = static_cast<PTZControls *>(ptz_data);
		if (pressed)
			ptzctrl->on_focusButton_auto_clicked(true);
	};
	auto autofocusoffcb = [](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
		PTZControls *ptzctrl = static_cast<PTZControls *>(ptz_data);
		if (pressed)
			ptzctrl->on_focusButton_auto_clicked(false);
	};
	registerHotkey("PTZ.PanTiltUpLeft", obs_module_text("PTZ.Action.PanTiltUpLeft"), cb, ui->panTiltButton_upleft);
	registerHotkey("PTZ.PanTiltLeft", obs_module_text("PTZ.Action.PanTiltLeft"), cb, ui->panTiltButton_left);
	registerHotkey("PTZ.PanTiltDownLeft", obs_module_text("PTZ.Action.PanTiltDownLeft"), cb,
		       ui->panTiltButton_downleft);
	registerHotkey("PTZ.PanTiltUpRight", obs_module_text("PTZ.Action.PanTiltUpRight"), cb,
		       ui->panTiltButton_upright);
	registerHotkey("PTZ.PanTiltRight", obs_module_text("PTZ.Action.PanTiltRight"), cb, ui->panTiltButton_right);
	registerHotkey("PTZ.PanTiltDownRight", obs_module_text("PTZ.Action.PanTiltDownRight"), cb,
		       ui->panTiltButton_downright);
	registerHotkey("PTZ.PanTiltUp", obs_module_text("PTZ.Action.PanTiltUp"), cb, ui->panTiltButton_up);
	registerHotkey("PTZ.PanTiltDown", obs_module_text("PTZ.Action.PanTiltDown"), cb, ui->panTiltButton_down);
	registerHotkey("PTZ.ZoomWide", obs_module_text("PTZ.Action.ZoomWide"), cb, ui->zoomButton_wide);
	registerHotkey("PTZ.ZoomTele", obs_module_text("PTZ.Action.ZoomTele"), cb, ui->zoomButton_tele);
	registerHotkey("PTZ.FocusAutoToggle", obs_module_text("PTZ.Action.FocusAutoToggle"), autofocustogglecb, this);
	registerHotkey("PTZ.FocusAutoOn", obs_module_text("PTZ.Action.FocusAutoOn"), autofocusoncb, this);
	registerHotkey("PTZ.FocusAutoOff", obs_module_text("PTZ.Action.FocusAutoOff"), autofocusoffcb, this);
	registerHotkey("PTZ.FocusNear", obs_module_text("PTZ.Action.FocusNear"), cb, ui->focusButton_far);
	registerHotkey("PTZ.FocusFar", obs_module_text("PTZ.Action.FocusFar"), cb, ui->focusButton_near);
	registerHotkey("PTZ.FocusOneTouch", obs_module_text("PTZ.Action.FocusOneTouch"), cb, ui->focusButton_onetouch);
	registerHotkey("PTZ.SelectPrev", obs_module_text("PTZ.Action.SelectPrev"), prevcb, ui->cameraList);
	registerHotkey("PTZ.SelectNext", obs_module_text("PTZ.Action.SelectNext"), nextcb, ui->cameraList);
	registerHotkey(
		"PTZ.ScenePrev", obs_module_text("PTZ.Action.ScenePrev"),
		[](void *, obs_hotkey_id, obs_hotkey *, bool pressed) {
			if (pressed)
				change_current_scene(-1);
		},
		nullptr);
	registerHotkey(
		"PTZ.SceneNext", obs_module_text("PTZ.Action.SceneNext"),
		[](void *, obs_hotkey_id, obs_hotkey *, bool pressed) {
			if (pressed)
				change_current_scene(1);
		},
		nullptr);

	auto preset_recall_cb = [](void *ptz_data, obs_hotkey_id hotkey, obs_hotkey_t *, bool pressed) {
		PTZControls *ptzctrl = static_cast<PTZControls *>(ptz_data);
		auto id = ptzctrl->preset_hotkey_map[hotkey];
		if (pressed)
			ptzctrl->presetRecall(id);
	};

	auto preset_set_cb = [](void *ptz_data, obs_hotkey_id hotkey, obs_hotkey_t *, bool pressed) {
		PTZControls *ptzctrl = static_cast<PTZControls *>(ptz_data);
		auto id = ptzctrl->preset_hotkey_map[hotkey];
		if (pressed)
			ptzctrl->presetSet(id);
	};

	for (int i = 0; i < 16; i++) {
		auto name = QString("PTZ.Recall%1").arg(i + 1);
		auto description = QString(obs_module_text("PTZ.Action.Preset.RecallNum")).arg(i + 1);
		auto hotkey = registerHotkey(QT_TO_UTF8(name), QT_TO_UTF8(description), preset_recall_cb, this);
		preset_hotkey_map[hotkey] = i;
		name = QString("PTZ.Save%1").arg(i + 1);
		description = QString(obs_module_text("PTZ.Action.Preset.SaveNum")).arg(i + 1);
		hotkey = registerHotkey(QT_TO_UTF8(name), QT_TO_UTF8(description), preset_set_cb, this);
		preset_hotkey_map[hotkey] = i;
	}

	registerHotkey(
		"PTZ.PresetPrev", obs_module_text("PTZ.Action.Preset.Prev"),
		[](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<PTZControls *>(ptz_data)->ui->presetListView->cursorUp();
		},
		this);
	registerHotkey(
		"PTZ.PresetNext", obs_module_text("PTZ.Action.Preset.Next"),
		[](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				static_cast<PTZControls *>(ptz_data)->ui->presetListView->cursorDown();
		},
		this);
	registerHotkey(
		"PTZ.PresetRecallSelected", obs_module_text("PTZ.Action.Preset.RecallSelected"),
		[](void *ptz_data, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (ptz_data && pressed) {
				auto ctrls = static_cast<PTZControls *>(ptz_data);
				auto index = ctrls->ui->presetListView->currentIndex();
				if (index.isValid())
					ctrls->on_presetListView_activated(index);
			}
		},
		this);
}

#if defined(ENABLE_JOYSTICK)
void PTZControls::joystickSetup()
{
	auto joysticks = QJoysticks::getInstance();
	joysticks->setVirtualJoystickEnabled(false);
	joysticks->updateInterfaces();
	connect(joysticks, &QJoysticks::axisEvent, this, &PTZControls::joystickAxisEvent);
	connect(joysticks, &QJoysticks::buttonEvent, this, &PTZControls::joystickButtonEvent);
	connect(joysticks, &QJoysticks::POVEvent, this, &PTZControls::joystickPOVEvent);
}

void PTZControls::setJoystickEnabled(bool enable)
{
	/* Stop camera on state change */
	setPanTilt(0, 0);
	setZoom(0);
	m_joystick_enable = enable;
}

void PTZControls::setJoystickSpeed(double speed)
{
	m_joystick_speed = speed;
	/* Immediatly apply the deadzone */
	auto jd = QJoysticks::getInstance()->getInputDevice(m_joystick_id);
	joystickAxesChanged(jd, 0b11111111);
}

void PTZControls::setJoystickDeadzone(double deadzone)
{
	m_joystick_deadzone = std::clamp(deadzone, 0.0, 0.5);
	/* Immediatly apply the deadzone */
	auto jd = QJoysticks::getInstance()->getInputDevice(m_joystick_id);
	joystickAxesChanged(jd, 0b11111111);
}

double PTZControls::readAxis(const QJoystickDevice *jd, int axis, bool invert)
{
	if (axis < 0 || !jd || axis >= jd->axes.size())
		return 0.0;
	double v = jd->axes.at(axis) * (invert ? -1 : 1);
	if (abs(v) < m_joystick_deadzone)
		return 0.0;
	return std::copysign((abs(v) - m_joystick_deadzone) / (1.0 - m_joystick_deadzone), v);
}

void PTZControls::joystickAxesChanged(const QJoystickDevice *jd, uint32_t updated)
{
	bool isLocked = liveMoveLockActive() &&
			ui->cameraList->currentIndex().data(PTZListModel::IsLockedRole).toBool();
	if (isLocked || !m_joystick_enable || !jd || jd->id != m_joystick_id)
		return;
	int panTiltMask = (1 << joystick_pan_axis) | (1 << joystick_tilt_axis);
	if (updated & panTiltMask)
		setPanTilt(readAxis(jd, joystick_pan_axis, joystick_pan_invert),
			   -readAxis(jd, joystick_tilt_axis, joystick_tilt_invert));
	if (updated & (1 << joystick_zoom_axis))
		setZoom(-readAxis(jd, joystick_zoom_axis, joystick_zoom_invert));
	if (updated & (1 << joystick_focus_axis))
		setFocus(-readAxis(jd, joystick_focus_axis, joystick_focus_invert));
}

void PTZControls::joystickAxisEvent(const QJoystickAxisEvent evt)
{
	joystickAxesChanged(evt.joystick, 1 << evt.axis);
}

void PTZControls::joystickPOVEvent(const QJoystickPOVEvent evt)
{
	if (!m_joystick_enable || evt.joystick->id != m_joystick_id)
		return;
	switch (evt.angle) {
	case 0:
		ui->presetListView->cursorUp();
		break;
	case 180:
		ui->presetListView->cursorDown();
		break;
	}
}

static obs_hotkey_id lookup_obs_hotkey_id(QString hotkey_name)
{
	obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
	auto data = std::make_tuple(hotkey_name, &id);
	using data_t = decltype(data);
	if (hotkey_name == "")
		return OBS_INVALID_HOTKEY_ID;
	obs_enum_hotkeys(
		[](void *data, obs_hotkey_id id, obs_hotkey_t *key) {
			data_t &d = *static_cast<data_t *>(data);
			if (std::get<0>(d) == obs_hotkey_get_name(key)) {
				*std::get<1>(d) = id;
				return false;
			}
			return true;
		},
		&data);
	return id;
}

void PTZControls::joystickButtonEvent(const QJoystickButtonEvent evt)
{
	if (!m_joystick_enable || evt.joystick->id != m_joystick_id)
		return;
	auto hotkey_id = lookup_obs_hotkey_id(joystick_button_hotkey_mappings[evt.button]);
	if (hotkey_id != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_trigger_routed_callback(hotkey_id, evt.pressed);
}
#endif /* ENABLE_JOYSTICK */

void PTZControls::setJoystickAxisAction(size_t axis, ptz_joy_action_id action)
{
	if (joystick_axis_actions[axis] == action)
		return;
	joystick_axis_actions[axis] = action;

	// Clear if this is an axis already used
	if (joystick_pan_axis == (int)axis)
		joystick_pan_axis = -1;
	if (joystick_tilt_axis == (int)axis)
		joystick_tilt_axis = -1;
	if (joystick_zoom_axis == (int)axis)
		joystick_zoom_axis = -1;
	if (joystick_focus_axis == (int)axis)
		joystick_focus_axis = -1;

	int old_axis = -1;
	if ((action == PTZ_JOY_ACTION_PAN || action == PTZ_JOY_ACTION_PAN_INVERT) && joystick_pan_axis != (int)axis) {
		old_axis = joystick_pan_axis;
		joystick_pan_axis = (int)axis;
		joystick_pan_invert = action == PTZ_JOY_ACTION_PAN_INVERT;
	} else if ((action == PTZ_JOY_ACTION_TILT || action == PTZ_JOY_ACTION_TILT_INVERT) &&
		   joystick_tilt_axis != (int)axis) {
		old_axis = joystick_tilt_axis;
		joystick_tilt_axis = (int)axis;
		joystick_tilt_invert = action == PTZ_JOY_ACTION_TILT_INVERT;
	} else if ((action == PTZ_JOY_ACTION_ZOOM || action == PTZ_JOY_ACTION_ZOOM_INVERT) &&
		   joystick_zoom_axis != (int)axis) {
		old_axis = joystick_zoom_axis;
		joystick_zoom_axis = (int)axis;
		joystick_zoom_invert = action == PTZ_JOY_ACTION_ZOOM_INVERT;
	} else if ((action == PTZ_JOY_ACTION_FOCUS || action == PTZ_JOY_ACTION_FOCUS_INVERT) &&
		   joystick_focus_axis != (int)axis) {
		old_axis = joystick_focus_axis;
		joystick_focus_axis = (int)axis;
		joystick_focus_invert = action == PTZ_JOY_ACTION_FOCUS_INVERT;
	}
	if (old_axis != -1)
		emit joystickAxisActionChanged(old_axis, PTZ_JOY_ACTION_NONE);
	emit joystickAxisActionChanged(axis, action);
}

void PTZControls::setJoystickButtonHotkey(size_t button, QString hotkey_name)
{
	if (joystick_button_hotkey_mappings[button] == hotkey_name)
		return;
	if (hotkey_name == "") {
		joystick_button_hotkey_mappings.remove(button);
		emit joystickButtonHotkeyChanged(button, "");
		return;
	}
	joystick_button_hotkey_mappings[button] = hotkey_name;
	emit joystickButtonHotkeyChanged(button, hotkey_name);
}

void PTZControls::copyActionsDynamicProperties()
{
	// Themes need the QAction dynamic properties
	for (QAction *x : ui->ptzToolbar->actions()) {
		QWidget *temp = ui->ptzToolbar->widgetForAction(x);

		for (QByteArray &y : x->dynamicPropertyNames()) {
			temp->setProperty(y, x->property(y));
		}
	}
}

/*
 * Save/Load configuration methods
 */
void PTZControls::SaveConfig()
{
	char *file = obs_module_config_path("config.json");
	if (!file)
		return;

	OBSDataAutoRelease savedata = obs_data_create();

	obs_data_set_string(savedata, "splitter_state", ui->splitter->saveState().toBase64().constData());
	obs_data_set_string(savedata, "vertsplitter_state", ui->vertsplitter->saveState().toBase64().constData());

	if (auto *framing = ptzframe::FramingManager::instance())
		framing->saveSettings(savedata);
	obs_data_set_bool(savedata, "live_moves_disabled", liveMoveLockEnabled());
	obs_data_set_bool(savedata, "autoselect_enabled", autoselectEnabled());
	obs_data_set_bool(savedata, "preset_list_visible", !operatorMode());
	obs_data_set_bool(savedata, "speed_ramp_enabled", speedRampEnabled());
	obs_data_set_bool(savedata, "onscreen_joystick_enabled", ui->pantiltStack->currentIndex() != 0);
	obs_data_set_bool(savedata, "joystick_enable", m_joystick_enable);
	obs_data_set_int(savedata, "joystick_id", m_joystick_id);
	obs_data_set_double(savedata, "joystick_speed", m_joystick_speed);
	obs_data_set_double(savedata, "joystick_deadzone", m_joystick_deadzone);

	OBSDataArrayAutoRelease axis_actions = obs_data_array_create();
	for (auto axis : joystick_axis_actions.keys()) {
		if (joystick_axis_actions[axis] == PTZ_JOY_ACTION_NONE)
			continue;
		OBSDataAutoRelease d = obs_data_create();
		obs_data_set_int(d, "axis", axis);
		obs_data_set_int(d, "action", joystick_axis_actions[axis]);
		obs_data_array_push_back(axis_actions, d);
	}
	obs_data_set_array(savedata, "joystick_axis_actions", axis_actions);

	OBSDataArrayAutoRelease button_actions = obs_data_array_create();
	for (auto button : joystick_button_hotkey_mappings.keys()) {
		auto hotkey_name = joystick_button_hotkey_mappings[button];
		if (hotkey_name == "")
			continue;
		OBSDataAutoRelease d = obs_data_create();
		obs_data_set_int(d, "button", button);
		obs_data_set_string(d, "hotkey", QT_TO_UTF8(hotkey_name));
		obs_data_array_push_back(button_actions, d);
	}
	obs_data_set_array(savedata, "joystick_button_hotkeys", button_actions);
	if (ui->cameraList->currentIndex().isValid())
		obs_data_set_int(savedata, "current_selected",
				 ui->cameraList->currentIndex().data(PTZListModel::DeviceIdRole).toInt());

	OBSDataArrayAutoRelease devices = obs_data_array_create();
	ptzDeviceList.save(devices.Get());
	obs_data_set_array(savedata, "devices", devices);

	/* Save data structure to json */
	if (!obs_data_save_json_pretty_safe(savedata, file, "tmp", "bak")) {
		char *path = obs_module_config_path("");
		if (path) {
			os_mkdirs(path);
			bfree(path);
		}
		obs_data_save_json_safe(savedata, file, "tmp", "bak");
	}
	bfree(file);
}

/* Module config folder (plugin_config/<module>) without a trailing separator */
static QString moduleConfigDir()
{
	char *path = obs_module_config_path("");
	if (!path)
		return QString();
	QString dir = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromUtf8(path)));
	bfree(path);
	return dir;
}

/* Sibling folder of the module config folder, e.g. plugin_config/obs-ptz */
static QString siblingConfigDir(const QString &configDir, const char *name)
{
	if (configDir.isEmpty())
		return QString();
	return QDir::cleanPath(QFileInfo(configDir).dir().filePath(QString::fromUtf8(name)));
}

/*
 * The Hall Edition stores its configuration in plugin_config/obs-ptz-hall.
 * On first run copy (never move) everything from the upstream obs-ptz config
 * folder so existing cameras, presets and LUTs carry over. LUT paths stored in
 * the config are left as they are: the upstream folder is never deleted, and
 * keeping them unchanged keeps them matching the image_path saved in existing
 * scene collections' LUT filters (applyPresetLut uses that match to decide
 * whether the loaded LUT is ours to clear).
 */
static void migrateUpstreamConfig()
{
	const QString newDir = moduleConfigDir();
	const QString oldDir = siblingConfigDir(newDir, "obs-ptz");
	if (newDir.isEmpty() || oldDir.isEmpty() || oldDir == newDir)
		return;
	/* config.json.bak alone means an interrupted safe-save; LoadConfig
	 * recovers from it, so it must not be overwritten by upstream's config */
	if (QFileInfo::exists(newDir + "/config.json") || QFileInfo::exists(newDir + "/config.json.bak") ||
	    !QFileInfo(oldDir).isDir())
		return;

	int copied = 0, failed = 0;
	QDir src(oldDir);
	QDirIterator it(oldDir, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
	while (it.hasNext()) {
		const QString from = it.next();
		const QString to = newDir + "/" + src.relativeFilePath(from);
		if (QFileInfo::exists(to))
			continue;
		QDir().mkpath(QFileInfo(to).absolutePath());
		if (QFile::copy(from, to))
			copied++;
		else
			failed++;
	}
	blog(LOG_INFO, "Migrated configuration from %s to %s (%d files copied, %d failed)", QT_TO_UTF8(oldDir),
	     QT_TO_UTF8(newDir), copied, failed);
}

void PTZControls::LoadConfig()
{
	migrateUpstreamConfig();

	char *file = obs_module_config_path("config.json");
	OBSDataArray array;

	if (!file)
		return;

	OBSDataAutoRelease loaddata = obs_data_create_from_json_file_safe(file, "bak");
	if (!loaddata) {
		/* Try loading from the old (pre obs-ptz) ptz-controls configuration path */
		const QString legacy = siblingConfigDir(moduleConfigDir(), "ptz-controls");
		if (!legacy.isEmpty()) {
			const QString legacyFile = legacy + "/config.json";
			loaddata = obs_data_create_from_json_file_safe(QT_TO_UTF8(legacyFile), "bak");
		}
	}
	bfree(file);
	if (!loaddata)
		return;
	obs_data_set_default_int(loaddata, "current_speed", 50);
	obs_data_set_default_int(loaddata, "debug_log_level", LOG_INFO);
	obs_data_set_default_bool(loaddata, "live_moves_disabled", true);
	obs_data_set_default_bool(loaddata, "autoselect_enabled", true);
	obs_data_set_default_bool(loaddata, "speed_ramp_enabled", true);
	obs_data_set_default_bool(loaddata, "onscreen_joystick_enabled", false);
	obs_data_set_default_bool(loaddata, "joystick_enable", false);
	obs_data_set_default_int(loaddata, "joystick_id", -1);
	obs_data_set_default_double(loaddata, "joystick_speed", 1.0);
	obs_data_set_default_double(loaddata, "joystick_deadzone", 0.0);

	if (auto *framing = ptzframe::FramingManager::instance())
		framing->loadSettings(loaddata);
	live_move_lock_enabled = obs_data_get_bool(loaddata, "live_moves_disabled");
	autoselect_enabled = obs_data_get_bool(loaddata, "autoselect_enabled");
	/* The older "operator_mode" key is ignored on purpose: it was saved as
	 * false for everyone who never chose it, which would keep the preset
	 * list on screen after an update */
	setOperatorMode(!obs_data_get_bool(loaddata, "preset_list_visible"));
	speed_ramp_enabled = obs_data_get_bool(loaddata, "speed_ramp_enabled");
	ui->pantiltStack->setCurrentIndex(obs_data_get_bool(loaddata, "onscreen_joystick_enabled") ? 1 : 0);
	m_joystick_enable = obs_data_get_bool(loaddata, "joystick_enable");
	m_joystick_id = (int)obs_data_get_int(loaddata, "joystick_id");
	m_joystick_speed = obs_data_get_double(loaddata, "joystick_speed");
	m_joystick_deadzone = obs_data_get_double(loaddata, "joystick_deadzone");

	OBSDataArrayAutoRelease axis_actions = obs_data_get_array(loaddata, "joystick_axis_actions");
	for (size_t i = 0; i < obs_data_array_count(axis_actions); i++) {
		OBSDataAutoRelease d = obs_data_array_item(axis_actions, i);
		auto axis = obs_data_get_int(d, "axis");
		auto action = obs_data_get_int(d, "action");
		setJoystickAxisAction(axis, action);
	}

	OBSDataArrayAutoRelease button_actions = obs_data_get_array(loaddata, "joystick_button_hotkeys");
	for (size_t i = 0; i < obs_data_array_count(button_actions); i++) {
		OBSDataAutoRelease d = obs_data_array_item(button_actions, i);
		auto button = obs_data_get_int(d, "button");
		auto hotkey_name = obs_data_get_string(d, "hotkey");
		setJoystickButtonHotkey(button, hotkey_name);
	}

	const char *splitterStateStr = obs_data_get_string(loaddata, "splitter_state");
	if (splitterStateStr) {
		QByteArray splitterState = QByteArray::fromBase64(QByteArray(splitterStateStr));
		ui->splitter->restoreState(splitterState);
	}

	const char *vertsplitterStateStr = obs_data_get_string(loaddata, "vertsplitter_state");
	if (vertsplitterStateStr) {
		QByteArray splitterState = QByteArray::fromBase64(QByteArray(vertsplitterStateStr));
		ui->vertsplitter->restoreState(splitterState);
	}

	array = obs_data_get_array(loaddata, "devices");
	obs_data_array_release(array);
	ptz_devices_set_config(array);
	ui->cameraList->setCurrentIndex(
		ptzDeviceList.indexFromDeviceId(obs_data_get_int(loaddata, "current_selected")));
}

void PTZControls::setAutoselectEnabled(bool enabled)
{
	if (enabled == autoselect_enabled)
		return;
	autoselect_enabled = enabled;
	emit autoselectEnabledChanged(enabled);
}

void PTZControls::setLiveMoveLockEnabled(bool enable)
{
	if (enable == live_move_lock_enabled)
		return;
	live_move_lock_enabled = enable;
	updateMoveControls();
	emit liveMoveLockEnabledChanged(enable);
}

void PTZControls::setSpeedRampEnabled(bool enabled)
{
	if (enabled == speed_ramp_enabled)
		return;
	speed_ramp_enabled = enabled;
	emit speedRampEnabledChanged(enabled);
}

/**
 * PTZControls::callCurrentDevice - Helpers for sending device commands
 *
 * These are helper methods for sending commands through to a PTZ
 * device. The first method accepts a calldata structure with all the
 * command's arguments. The variants are argument helper versions that
 * handle the most common calling cases, freeing the caller from
 * creating a calldata structure.
 *
 * The argument helpers all use a fixed-stack instance of calldata. This
 * is faster because it puts all the data onto the stack and doesn't
 * require calls to bzalloc()/bfree() in the calldata code.
 */
bool PTZControls::callCurrentDevice(const char *method, calldata_t *cd) const
{
	return ptzDeviceList.callDevice(ui->cameraList->currentIndex(), method, cd);
}

bool PTZControls::callCurrentDevice(const char *method, const char *arg, long long val) const
{
	calldata cd;
	uint8_t stack[128];
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_int(&cd, arg, val);
	return callCurrentDevice(method, &cd);
}

bool PTZControls::callCurrentDevice(const char *method, const char *arg, double val) const
{
	calldata cd;
	uint8_t stack[128];
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_float(&cd, arg, val);
	return callCurrentDevice(method, &cd);
}

bool PTZControls::callCurrentDevice(const char *method, const char *arg, bool val) const
{
	calldata cd;
	uint8_t stack[128];
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_bool(&cd, arg, val);
	return callCurrentDevice(method, &cd);
}

void PTZControls::accelTimerHandler()
{
	calldata cd;
	uint8_t stack[128];
	calldata_init_fixed(&cd, stack, sizeof(stack));

	if (!ui->cameraList->currentIndex().isValid()) {
		accel_timer.stop();
		return;
	}

	if (pan_accel || tilt_accel) {
		pan_speed = std::clamp(pan_speed + pan_accel, -1.0, 1.0);
		if (std::abs(pan_speed) == 1.0)
			pan_accel = 0.0;
		tilt_speed = std::clamp(tilt_speed + tilt_accel, -1.0, 1.0);
		if (std::abs(tilt_speed) == 1.0)
			tilt_accel = 0.0;
		calldata_set_float(&cd, "pan", pan_speed);
		calldata_set_float(&cd, "tilt", tilt_speed);
	}

	if (zoom_accel) {
		zoom_speed = std::clamp(zoom_speed + zoom_accel, -1.0, 1.0);
		if (std::abs(zoom_speed) == 1.0)
			zoom_accel = 0.0;
		calldata_set_float(&cd, "zoom", zoom_speed);
	}

	if (focus_accel) {
		focus_speed = std::clamp(focus_speed + focus_accel, -1.0, 1.0);
		if (std::abs(focus_speed) == 1.0)
			focus_accel = 0.0;
		calldata_set_float(&cd, "focus", focus_speed);
	}

	callCurrentDevice("ptz_move", &cd);

	if (pan_accel == 0.0 && tilt_accel == 0.0 && zoom_accel == 0.0 && focus_accel == 0.0)
		accel_timer.stop();
}

void PTZControls::setPanTilt(double pan, double tilt, double pan_accel_, double tilt_accel_)
{
	/* Any newer move or stop replaces a held arrow waiting to speed up */
	tap_timer.stop();

	pan_speed = pan;
	tilt_speed = tilt;
	pan_accel = pan_accel_;
	tilt_accel = tilt_accel_;
	pantiltingFlag = pan != 0 || tilt != 0;

	if (pan_accel != 0 || tilt_accel != 0)
		accel_timer.start(2000 / 20);

	calldata cd;
	uint8_t stack[128];
	calldata_init_fixed(&cd, stack, sizeof(stack));
	calldata_set_float(&cd, "pan", pan_speed);
	calldata_set_float(&cd, "tilt", tilt_speed);
	callCurrentDevice("ptz_move", &cd);
	calldata_free(&cd);
}

/* An arrow starts at the slowest speed and stays there for this long, so that
 * a single tap is a small nudge. Only a longer hold speeds up. */
static const int tap_time_ms = 250;
static const double tap_speed = 0.05;
static const double ramp_step = 0.05;

void PTZControls::keypressPanTilt(double pan, double tilt)
{
	auto modifiers = QGuiApplication::keyboardModifiers();
	bool fast = modifiers.testFlag(Qt::ControlModifier);
	bool slow = modifiers.testFlag(Qt::ShiftModifier);
	double speed = fast ? 1.0 : tap_speed;

	setPanTilt(pan * speed, tilt * speed);

	if ((pan != 0 || tilt != 0) && !fast && !slow) {
		held_pan = pan;
		held_tilt = tilt;
		tap_timer.start(tap_time_ms);
	}
}

/* The arrow is still down, so it is a hold and not a tap */
void PTZControls::tapTimerHandler()
{
	if (speedRampEnabled()) {
		double speed = tap_speed + ramp_step;
		setPanTilt(held_pan * speed, held_tilt * speed, held_pan * ramp_step, held_tilt * ramp_step);
	} else {
		setPanTilt(held_pan * 0.5, held_tilt * 0.5);
	}
}

/** setZoom(double speed)
 *
 * Direction:
 *   speed < 0: Zoom out (wide)
 *   speed = 0: Stop Zooming
 *   speed > 0: Zoom in (tele)
 */
void PTZControls::setZoom(double zoom)
{
	auto modifiers = QGuiApplication::keyboardModifiers();
	double speed = 0.5;
	zoomingFlag = (zoom != 0.0);
	if (modifiers.testFlag(Qt::ControlModifier))
		speed = 1.0;
	else if (modifiers.testFlag(Qt::ShiftModifier))
		speed = 0.1;

	callCurrentDevice("ptz_move", "zoom", zoom * speed);
}

void PTZControls::setFocus(double focus)
{
	auto modifiers = QGuiApplication::keyboardModifiers();
	double speed = 0.5;
	focusingFlag = (focus != 0.0);
	if (modifiers.testFlag(Qt::ControlModifier))
		speed = 1.0;
	else if (modifiers.testFlag(Qt::ShiftModifier))
		speed = 0.1;

	callCurrentDevice("ptz_move", "focus", focus * speed);
}

/* The pan/tilt buttons are a large block of simple and mostly identical code.
 * Use C preprocessor macro to create all the duplicate functions */
#define button_pantilt_actions(direction, x, y)                     \
	void PTZControls::on_panTiltButton_##direction##_pressed()  \
	{                                                           \
		keypressPanTilt(x, y);                              \
	}                                                           \
	void PTZControls::on_panTiltButton_##direction##_released() \
	{                                                           \
		keypressPanTilt(0, 0);                              \
	}

button_pantilt_actions(up, 0, 1);
button_pantilt_actions(upleft, -1, 1);
button_pantilt_actions(upright, 1, 1);
button_pantilt_actions(left, -1, 0);
button_pantilt_actions(right, 1, 0);
button_pantilt_actions(down, 0, -1);
button_pantilt_actions(downleft, -1, -1);
button_pantilt_actions(downright, 1, -1);

void PTZControls::on_panTiltButton_home_released()
{
	callCurrentDevice("ptz_home_recall");
}

void PTZControls::onHomeButtonContextMenu(const QPoint &pos)
{
	if (!ui->cameraList->currentIndex().data(PTZListModel::SupportsSetHomeRole).toBool())
		return;
	QMenu menu(this);
	QAction *setHome = menu.addAction(obs_module_text("PTZ.Action.SetHome"));
	QAction *picked = menu.exec(ui->panTiltButton_home->mapToGlobal(pos));
	if (picked == setHome)
		callCurrentDevice("ptz_home_save");
}

/* There are fewer buttons for zoom or focus; so don't bother with macros */
void PTZControls::on_zoomButton_tele_pressed()
{
	setZoom(1);
}

void PTZControls::on_zoomButton_tele_released()
{
	setZoom(0);
}

void PTZControls::on_zoomButton_wide_pressed()
{
	setZoom(-1);
}

void PTZControls::on_zoomButton_wide_released()
{
	setZoom(0);
}

void PTZControls::on_focusButton_auto_clicked(bool checked)
{
	setAutofocusEnabled(checked);
	callCurrentDevice("ptz_set", "focus_af_enabled", checked);
}

void PTZControls::on_focusButton_near_pressed()
{
	setFocus(1);
}

void PTZControls::on_focusButton_near_released()
{
	setFocus(0);
}

void PTZControls::on_focusButton_far_pressed()
{
	setFocus(-1);
}

void PTZControls::on_focusButton_far_released()
{
	setFocus(0);
}

void PTZControls::on_focusButton_onetouch_clicked()
{
	callCurrentDevice("ptz_set", "focus_onetouch_trigger", true);
}

void PTZControls::setAutofocusEnabled(bool autofocus_on)
{
	ui->focusButton_auto->setChecked(autofocus_on);
	ui->focusButton_near->setEnabled(!autofocus_on);
	ui->focusButton_far->setEnabled(!autofocus_on);
	ui->focusButton_onetouch->setEnabled(!autofocus_on);
}

void PTZControls::updateMoveControls()
{
	bool is_locked = liveMoveLockActive() &&
			 ui->cameraList->currentIndex().data(PTZListModel::IsLockedRole).toBool();

	ui->movementControlsWidget->setEnabled(!is_locked);
	ui->cameraList->update();
	ui->presetListView->setEnabled(!is_locked);

	RefreshToolBarStyling(ui->ptzToolbar);
}

void PTZControls::currentChanged(QModelIndex current, QModelIndex previous)
{
	/* Switching the preset list to another camera drops an open name editor
	 * without closeEditor() */
	createPendingPresetScene();

	PTZDevice *ptz = ptzDeviceList.getDevice(previous);
	accel_timer.stop();
	tap_timer.stop();
	if (ptz)
		disconnect(ptz, nullptr, this, nullptr);
	if (pantiltingFlag || zoomingFlag || focusingFlag)
		ptzDeviceList.callDevice(previous, "ptz_stop");
	pantiltingFlag = false;
	zoomingFlag = false;
	focusingFlag = false;
	pan_speed = pan_accel = 0.0;
	tilt_speed = tilt_accel = 0.0;
	zoom_speed = zoom_accel = 0.0;
	focus_speed = focus_accel = 0.0;

	ptz = ptzDeviceList.getDevice(current);
	if (ptz) {
		ui->presetListView->setModel(ptz->presetModel());
		presetUpdateActions();
		auto *selectionModel = ui->presetListView->selectionModel();
		if (selectionModel)
			connect(selectionModel, &QItemSelectionModel::currentChanged, this,
				&PTZControls::presetUpdateActions);
		connect(ptz, &PTZDevice::settingsChanged, this, &PTZControls::settingsChanged);
		connect(ptz, &PTZDevice::presetAutosaved, this, &PTZControls::onPresetAutosaved);
		/* Tell the operator why scene moves and autosave stop while the
		 * colour wizard has this camera */
		auto paused_text = QString(obs_module_text("PTZ.Colour.Suggest.Paused")).toHtmlEscaped();
		connect(ptz, &PTZDevice::calibrationLeaseChanged, this, [this, paused_text](bool leased) {
			if (leased)
				showNotice(paused_text);
			else if (noticeLabel->isVisible() && noticeLabel->text() == paused_text)
				noticeLabel->hide();
		});
		if (ptz->calibrationLeased())
			showNotice(paused_text);
		settingsChanged();
	}

	updateMoveControls();
	attachFramingUi(ptz);
	emit currentDeviceChanged(ptz);
}

void PTZControls::settingsChanged()
{
	auto index = ui->cameraList->currentIndex();
	calldata cd = {};
	calldata_set_string(&cd, "property", "focus_af_enabled");
	ptzDeviceList.callDevice(index, "ptz_get", &cd);
	setAutofocusEnabled(calldata_bool(&cd, "focus_af_enabled"));
	calldata_free(&cd);
}

void PTZControls::presetSet(long long preset_id)
{
	callCurrentDevice("ptz_preset_save", "preset_id", preset_id);
}

void PTZControls::presetRecall(long long preset_id)
{
	/* While the colour wizard has this camera, recalls from the proc
	 * handler (PTZ Action sources, websocket) are ignored by the device.
	 * The dock's own recalls (list, hotkeys - which Stream Deck and
	 * websocket can trigger as well) would move the camera off the card
	 * and put the shot's remembered picture back mid-measurement: refuse
	 * them and say why (the colour wizard moves the camera itself). May run
	 * on the hotkey thread: the notice is shown from the UI thread */
	PTZDevice *ptz = currentDevice();
	if (ptz && ptz->calibrationLeased()) {
		blog(LOG_INFO, "[%s] preset %lld not recalled: camera colour is being set up",
		     QT_TO_UTF8(ptz->objectName()), preset_id);
		QMetaObject::invokeMethod(
			this,
			[this]() {
				showNotice(
					QString(obs_module_text("PTZ.Colour.Suggest.RecallBlocked")).toHtmlEscaped());
			},
			Qt::QueuedConnection);
		return;
	}
	callCurrentDevice("ptz_preset_recall", "preset_id", preset_id);
}

void PTZControls::presetReset(long long preset_id)
{
	callCurrentDevice("ptz_preset_clear", "preset_id", preset_id);
}

int PTZControls::presetIndexToId(QModelIndex index)
{
	if (index.isValid())
		return index.data(Qt::UserRole).toInt();
	return -1;
}

void PTZControls::presetUpdateActions()
{
	auto index = ui->presetListView->currentIndex();
	auto model = ui->presetListView->model();
	int count = model ? model->rowCount() : 0;
	ui->actionPresetAdd->setEnabled(model != nullptr);
	ui->actionPresetRemove->setEnabled(index.isValid());
	ui->actionPresetMoveUp->setEnabled(index.isValid() && count > 1 && index.row() > 0);
	ui->actionPresetMoveDown->setEnabled(index.isValid() && count > 1 && index.row() < count - 1);
	RefreshToolBarStyling(ui->ptzToolbar);
}

void PTZControls::on_presetListView_activated(QModelIndex index)
{
	presetRecall(presetIndexToId(index));
}

void PTZControls::on_pantiltStack_customContextMenuRequested(const QPoint &pos)
{
	QPoint globalpos = ui->pantiltStack->mapToGlobal(pos);
	QMenu menu;
	bool enabled = (ui->pantiltStack->currentIndex() != 0);

	QAction *touchpadAction = menu.addAction(obs_module_text("PTZ.Dock.OnscreenJoystick"));
	touchpadAction->setCheckable(true);
	touchpadAction->setChecked(enabled);
	QAction *action = menu.exec(globalpos);
	if (action == nullptr)
		return;

	if (action == touchpadAction)
		ui->pantiltStack->setCurrentIndex(!enabled ? 1 : 0);
}

void PTZControls::on_presetListView_customContextMenuRequested(const QPoint &pos)
{
	QPoint globalpos = ui->presetListView->mapToGlobal(pos);
	QModelIndex index = ui->presetListView->indexAt(pos);
	QMenu presetContext;
	PTZDevice *ptz = currentDevice();
	int preset_id = presetIndexToId(index);
	QAction *rememberAction = nullptr, *autosaveAction = nullptr, *undoAction = nullptr;
	QAction *lutAction = nullptr, *lutClearAction = nullptr, *calibrateAction = nullptr;
	QAction *removeColourAction = nullptr;
	QAction *framingSaveAction = nullptr, *framingAutoAction = nullptr, *framingClearAction = nullptr;
	auto *framingMgr = ptzframe::FramingManager::instance();
	ptzframe::FramingController *framing = framingMgr && framingMgr->modelLoaded() ? framingMgr->controllerFor(ptz)
										       : nullptr;
	if (index.isValid()) {
		presetContext.addAction(ui->actionPresetRename);
		presetContext.addAction(ui->actionPresetSave);
		presetContext.addAction(ui->actionPresetClear);
		presetContext.addAction(ui->actionPresetRemove);
		if (ptz && preset_id >= 0) {
			presetContext.addSeparator();
			if (!ptz->pictureControls().isEmpty()) {
				rememberAction = presetContext.addAction(obs_module_text("PTZ.Preset.RememberPicture"));
				rememberAction->setCheckable(true);
				rememberAction->setChecked(ptz->presetRemembersPicture(preset_id));
				rememberAction->setToolTip(obs_module_text("PTZ.Preset.RememberPicture.Tooltip"));
			}
			if (ptz->autosaveEnabled()) {
				autosaveAction = presetContext.addAction(obs_module_text("PTZ.Preset.Autosave"));
				autosaveAction->setCheckable(true);
				autosaveAction->setChecked(ptz->presetAutosaveAllowed(preset_id));
			}
			if (ptz->canUndoAutosave(preset_id))
				undoAction = presetContext.addAction(obs_module_text("PTZ.Preset.UndoAutosave"));
			QString lut = ptz->presetLut(preset_id);
			/* A camera that uses the Camera colour filter gets its fixes
			 * from "Calibrate"; picking a .cube is only offered there
			 * to change or clear one the shot already has */
			OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(ptz->objectName()));
			OBSSourceAutoRelease colour_filter = ptz_color_filter_find(source);
			if (!colour_filter || !lut.isEmpty())
				lutAction = presetContext.addAction(
					lut.isEmpty() ? QString(obs_module_text("PTZ.Preset.SetLut"))
						      : QString(obs_module_text("PTZ.Preset.ChangeLut"))
								.arg(QFileInfo(lut).fileName()));
			if (!lut.isEmpty())
				lutClearAction = presetContext.addAction(obs_module_text("PTZ.Preset.ClearLut"));
			if (ColorDock::instance() || !ptz->calibrateUrl().isEmpty())
				calibrateAction = presetContext.addAction(obs_module_text("PTZ.Preset.Calibrate"));
			if (!ColorSession::presetModelJson(ptz, preset_id).isEmpty())
				removeColourAction = presetContext.addAction(obs_module_text("PTZ.Colour.Menu.Remove"));
			if (framing) {
				presetContext.addSeparator();
				framingSaveAction =
					presetContext.addAction(obs_module_text("PTZ.Framing.SaveReference"));
				/* The reference is the picture as it is now: only for the
				 * shot the camera is on */
				bool on_shot = ptz->lastRecalledPreset() == preset_id;
				framingSaveAction->setEnabled(on_shot && framing->active());
				framingSaveAction->setToolTip(
					obs_module_text(on_shot ? "PTZ.Framing.SaveReference.Tooltip"
								: "PTZ.Framing.SaveReference.MoveFirst"));
				if (framing->hasReference(preset_id)) {
					framingAutoAction =
						presetContext.addAction(obs_module_text("PTZ.Framing.AutoShot"));
					framingAutoAction->setCheckable(true);
					framingAutoAction->setChecked(framing->autoFrameShot(preset_id));
					framingClearAction =
						presetContext.addAction(obs_module_text("PTZ.Framing.ClearReference"));
				}
			}
		}
	}
	presetContext.addAction(ui->actionPresetAdd);
	QAction *action = presetContext.exec(globalpos);
	if (!action || !ptz || preset_id < 0)
		return;
	if (action == rememberAction) {
		ptz->setPresetRemembersPicture(preset_id, rememberAction->isChecked());
	} else if (action == autosaveAction) {
		ptz->setPresetAutosaveAllowed(preset_id, autosaveAction->isChecked());
	} else if (action == undoAction) {
		ptz->undoAutosave(preset_id);
	} else if (action == lutAction) {
		QString start = ptz->presetLut(preset_id);
		if (start.isEmpty())
			start = ptz->lutDefaultPath();
		QString file = QFileDialog::getOpenFileName(this, obs_module_text("PTZ.Preset.SetLut"), start,
							    "LUT (*.cube *.png);;All files (*.*)");
		if (!file.isEmpty())
			ptz->setPresetLut(preset_id, file);
	} else if (action == lutClearAction) {
		ptz->setPresetLut(preset_id, QString());
	} else if (action == calibrateAction) {
		openCalibrate(ptz, preset_id);
	} else if (framing && action == framingSaveAction) {
		if (!framing->saveReferenceFromCurrent(preset_id))
			showNotice(QString(obs_module_text("PTZ.Framing.SaveFailed")).toHtmlEscaped());
	} else if (framing && action == framingAutoAction) {
		framing->setAutoFrameShot(preset_id, framingAutoAction->isChecked());
	} else if (framing && action == framingClearAction) {
		framing->clearReference(preset_id);
	} else if (action == removeColourAction) {
		QMessageBox box(this);
		box.setIcon(QMessageBox::Question);
		box.setWindowTitle(obs_module_text("PTZ.Colour.Menu.RemoveTitle"));
		QString name = ptz->presetName(preset_id);
		if (name.isEmpty())
			name = QString(obs_module_text("PTZ.Colour.Shot.Numbered")).arg(preset_id + 1);
		box.setText(QString(obs_module_text("PTZ.Colour.Menu.RemoveText")).arg(name));
		QPushButton *remove =
			box.addButton(obs_module_text("PTZ.Colour.Menu.RemoveButton"), QMessageBox::DestructiveRole);
		box.addButton(obs_module_text("PTZ.Colour.Cancel"), QMessageBox::RejectRole);
		box.exec();
		if (box.clickedButton() == remove)
			ColorSession::clearShot(ptz, preset_id);
	}
	SaveConfig();
}

void PTZControls::on_cameraList_customContextMenuRequested(const QPoint &pos)
{
	QPoint globalpos = ui->cameraList->mapToGlobal(pos);
	QModelIndex index = ui->cameraList->indexAt(pos);
	QMenu context;
	QAction *powerAction = nullptr;
	QAction *wbOnetouchAction = nullptr;
	bool power_on = false;

	if (index.isValid()) {
		calldata cd = {};
		calldata_set_string(&cd, "property", "power_on");
		ptzDeviceList.callDevice(index, "ptz_get", &cd);
		power_on = calldata_bool(&cd, "power_on");
		powerAction =
			context.addAction(obs_module_text(power_on ? "PTZ.Action.PowerOff" : "PTZ.Action.PowerOn"));

		calldata_set_string(&cd, "property", "wb_mode");
		ptzDeviceList.callDevice(index, "ptz_get", &cd);
		bool wb_onepush = (calldata_int(&cd, "wb_mode") == 3);
		if (wb_onepush)
			wbOnetouchAction = context.addAction(obs_module_text("PTZ.Action.WhiteBalance.OnePushTrigger"));
		context.addSeparator();

		calldata_free(&cd);
	}
	QAction *autoselectAction = context.addAction(obs_module_text("PTZ.Settings.CameraAutoselect"));
	autoselectAction->setCheckable(true);
	autoselectAction->setChecked(autoselectEnabled());
	connect(autoselectAction, &QAction::toggled, this, &PTZControls::setAutoselectEnabled);
	if (obs_frontend_preview_program_mode_active()) {
		QAction *blockliveAction = context.addAction(obs_module_text("PTZ.Settings.BlockLiveMoves"));
		blockliveAction->setCheckable(true);
		blockliveAction->setChecked(liveMoveLockEnabled());
		connect(blockliveAction, &QAction::toggled, this, &PTZControls::setLiveMoveLockEnabled);
	}
	QAction *operatorAction = context.addAction(obs_module_text("PTZ.Dock.OperatorMode"));
	operatorAction->setCheckable(true);
	operatorAction->setChecked(operatorMode());
	operatorAction->setToolTip(obs_module_text("PTZ.Dock.OperatorMode.Tooltip"));
	connect(operatorAction, &QAction::toggled, this, [this](bool on) {
		setOperatorMode(on);
		SaveConfig();
	});

	PTZDevice *ptz = ptzDeviceList.getDevice(index);
	QAction *pictureMenuAction = nullptr, *restoreAction = nullptr, *checkAction = nullptr,
		*calibrateAction = nullptr;
	if (ptz) {
		context.addSeparator();
		pictureMenuAction = context.addAction(obs_module_text("PTZ.Picture.Button.Tooltip"));
		if (!ptz->hallProfile().isEmpty()) {
			restoreAction = context.addAction(obs_module_text("PTZ.Picture.RestoreHall"));
			checkAction = context.addAction(obs_module_text("PTZ.Picture.Check"));
		}
		if (ColorDock::instance() || !ptz->calibrateUrl().isEmpty())
			calibrateAction = context.addAction(obs_module_text("PTZ.Dock.Calibrate"));
	}
	/* Automatic framing settings (only when this camera can auto-frame) */
	QAction *framingGeneralAction = nullptr, *framingBudgetAction = nullptr, *framingForgetAction = nullptr;
	auto *framingMgr = ptzframe::FramingManager::instance();
	ptzframe::FramingController *framing = framingMgr && framingMgr->modelLoaded() ? framingMgr->controllerFor(ptz)
										       : nullptr;
	if (framing) {
		context.addSeparator();
		framingGeneralAction = context.addAction(obs_module_text("PTZ.Framing.GeneralRules"));
		framingGeneralAction->setCheckable(true);
		framingGeneralAction->setChecked(framingMgr->settings().general_rules);
		framingGeneralAction->setToolTip(obs_module_text("PTZ.Framing.GeneralRules.Tooltip"));
		framingBudgetAction = context.addAction(QString(obs_module_text("PTZ.Framing.Budget")) + "…");
		framingForgetAction = context.addAction(obs_module_text("PTZ.Framing.ForgetUnits"));
	}
	context.addAction(ui->actionProperties);
	QAction *action = context.exec(globalpos);

	if (action == nullptr)
		return;
	if (action == pictureMenuAction) {
		PTZPictureDialog::showForDevice(ptz, this);
	} else if (action == restoreAction) {
		if (ptz->calibrationLeased())
			showNotice(QString(obs_module_text("PTZ.Colour.Suggest.RecallBlocked")).toHtmlEscaped());
		else
			ptz->applyPicture(ptz->hallProfile());
	} else if (action == checkAction) {
		runDriftCheck(false);
	} else if (action == calibrateAction) {
		openCalibrate(ptz, ptz->lastRecalledPreset());
	} else if (framing && action == framingGeneralAction) {
		framingMgr->setGeneralRules(framingGeneralAction->isChecked());
		SaveConfig();
	} else if (framing && action == framingBudgetAction) {
		bool ok = false;
		int ms = QInputDialog::getInt(this, obs_module_text("PTZ.Framing.Name"),
					      obs_module_text("PTZ.Framing.Budget"), framingMgr->settings().budget_ms,
					      500, 3000, 100, &ok);
		if (ok) {
			framingMgr->setBudgetMs(ms);
			SaveConfig();
		}
	} else if (framing && action == framingForgetAction) {
		framing->forgetUnits();
		SaveConfig();
	} else if (action == powerAction) {
		calldata cd = {};
		calldata_set_bool(&cd, "power_on", !power_on);
		ptzDeviceList.callDevice(index, "ptz_set", &cd);
		calldata_free(&cd);
	} else if (action == wbOnetouchAction) {
		calldata cd = {};
		calldata_set_bool(&cd, "wb_onepush_trigger", true);
		ptzDeviceList.callDevice(index, "ptz_set", &cd);
		calldata_free(&cd);
	}
}

void PTZControls::on_actionProperties_triggered()
{
	ptz_settings_show(ui->cameraList->currentIndex());
}

void PTZControls::on_actionPresetAdd_triggered()
{
	auto model = ui->presetListView->model();
	if (!model)
		return;
	auto row = model->rowCount();
	model->insertRows(row, 1);
	QModelIndex index = model->index(row, 0);
	if (index.isValid()) {
		/* May close the editor of the preset added before this one */
		ui->presetListView->setCurrentIndex(index);
		new_scene_ptz = currentDevice();
		new_scene_preset = presetIndexToId(index);
		ui->presetListView->edit(index);
		if (!ui->presetListView->isPersistentEditorOpen(index))
			createPendingPresetScene();
	}
	presetUpdateActions();
}

void PTZControls::createPendingPresetScene()
{
	QPointer<PTZDevice> ptz = new_scene_ptz;
	int preset_id = new_scene_preset;
	new_scene_ptz = nullptr;
	new_scene_preset = -1;
	if (!ptz || preset_id < 0)
		return;
	/* Queued: OBS adds the scene to its own list, which must not happen
	 * while the preset list is still closing its editor */
	QMetaObject::invokeMethod(
		this,
		[this, ptz, preset_id]() {
			if (ptz)
				createPresetScene(ptz, preset_id);
		},
		Qt::QueuedConnection);
}

/* Source names are shared by scenes and inputs: append a number if taken */
static QString unusedSourceName(const QString &base)
{
	QString name = base;
	for (int i = 2;; i++) {
		OBSSourceAutoRelease existing = obs_get_source_by_name(QT_TO_UTF8(name));
		if (!existing)
			return name;
		name = base + " " + QString::number(i);
	}
}

/**
 * Create a scene that shows the camera and recalls the preset when it goes live.
 * OBS adds the scene to its list but does not switch to it.
 */
void PTZControls::createPresetScene(PTZDevice *ptz, int preset_id)
{
	auto *model = ptz->presetModel();
	QString preset_name;
	for (int row = 0; row < model->rowCount(); row++) {
		auto index = model->index(row, 0);
		if (presetIndexToId(index) == preset_id)
			preset_name = index.data(Qt::DisplayRole).toString().trimmed();
	}
	if (preset_name.isEmpty())
		return; /* Removed again in the meantime */

	const QString scene_name = unusedSourceName(preset_name);
	OBSSceneAutoRelease scene = obs_scene_create(QT_TO_UTF8(scene_name));
	if (!scene) {
		blog(LOG_ERROR, "could not create scene '%s'", QT_TO_UTF8(scene_name));
		return;
	}

	OBSSourceAutoRelease camera = obs_get_source_by_name(QT_TO_UTF8(ptz->objectName()));
	obs_sceneitem_t *item = camera ? obs_scene_add(scene, camera) : nullptr;
	obs_video_info ovi;
	if (item && obs_get_video_info(&ovi)) {
		/* Fit to the canvas whatever resolution the camera sends */
		vec2 bounds;
		vec2_set(&bounds, (float)ovi.base_width, (float)ovi.base_height);
		obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
		obs_sceneitem_set_bounds(item, &bounds);
	}

	OBSDataAutoRelease settings = obs_data_create();
	ptz_action_source_preset_recall_settings(settings, ptz->getId(), (uint32_t)preset_id);
	const QString action_name = unusedSourceName(QString("PTZ Action: %1").arg(scene_name));
	OBSSourceAutoRelease action =
		obs_source_create("ptz_action_source", QT_TO_UTF8(action_name), settings, nullptr);
	if (!action || !obs_scene_add(scene, action))
		blog(LOG_ERROR, "could not add the PTZ Action to scene '%s'", QT_TO_UTF8(scene_name));

	showNotice(QString(obs_module_text(camera ? "PTZ.Preset.SceneCreated" : "PTZ.Preset.SceneCreatedNoCamera"))
			   .arg(scene_name.toHtmlEscaped()));
}

void PTZControls::on_actionPresetRemove_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	model->removeRows(index.row(), 1);
	presetUpdateActions();
}

void PTZControls::on_actionPresetMoveUp_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	model->moveRow(QModelIndex(), index.row(), QModelIndex(), index.row() - 1);
	presetUpdateActions();
}

void PTZControls::on_actionPresetMoveDown_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	model->moveRow(QModelIndex(), index.row(), QModelIndex(), index.row() + 2);
	presetUpdateActions();
}

void PTZControls::on_actionPresetRename_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	ui->presetListView->edit(index);
}

void PTZControls::on_actionPresetSave_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	presetSet(presetIndexToId(index));
}

void PTZControls::on_actionPresetClear_triggered()
{
	auto model = ui->presetListView->model();
	auto index = ui->presetListView->currentIndex();
	if (!model || !index.isValid())
		return;
	presetReset(presetIndexToId(index));
	ui->presetListView->model()->setData(index, "");
}

PTZDeviceListDelegate::PTZDeviceListDelegate(QObject *parent) : QStyledItemDelegate(parent)
{
	bool isDark = obs_frontend_is_theme_dark();
	lockedIcon = QIcon(isDark ? "theme:Dark/locked.svg" : ":res/images/locked.svg");
	unlockedIcon = QIcon(":res/images/unlocked.svg");
	disconnectedIcon = QIcon(isDark ? "theme:Dark/no_sources.svg" : ":res/images/no_sources.svg");
}

QSize PTZDeviceListDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
	auto size = QStyledItemDelegate::sizeHint(option, index);
	size.setWidth(25);
	return size;
}

PTZDeviceListDelegate::CellLayout PTZDeviceListDelegate::layoutCell(const QModelIndex &index,
								    const QStyleOptionViewItem &option) const
{
	QStyle *style = option.widget ? option.widget->style() : QApplication::style();
	CellLayout l;
	l.text = style->subElementRect(QStyle::SE_ItemViewItemText, &option, option.widget);
	l.lock = QRect();
	l.status = QRect();
	const int iconMargin = 1;
	const int textMargin = 2;
	const int iconSize = l.text.height();
	bool isLive = PTZControls::getInstance()->liveMoveLockActive() && index.data(PTZListModel::IsLiveRole).toBool();
	bool isConnected = index.data(PTZListModel::IsConnectedRole).toBool();

	if (isLive) {
		l.lock = QRect(l.text.right() - iconSize + iconMargin, l.text.top() + iconMargin,
			       iconSize - 2 * iconMargin, iconSize - 2 * iconMargin);
		l.text = l.text.marginsRemoved(QMargins(0, 0, iconSize, 0));
	}
	if (!isConnected) {
		l.status = QRect(l.text.right() - iconSize + iconMargin, l.text.top() + iconMargin,
				 iconSize - 2 * iconMargin, iconSize - 2 * iconMargin);
		l.text = l.text.marginsRemoved(QMargins(0, 0, iconSize, 0));
	}

	l.text = l.text.marginsRemoved(QMargins(textMargin, 0, textMargin, 0));
	return l;
}

/**
 * Add icon on right hand side of drawing area
 */
void PTZDeviceListDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
	bool isLocked = index.data(PTZListModel::IsLockedRole).toBool();

	QStyleOptionViewItem opt(option);
	initStyleOption(&opt, index);

	/* Draw the background highlight */
	QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
	style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, painter, opt.widget);

	/* Divide up the space into the label, status icon and lock icon */
	CellLayout l = layoutCell(index, opt);

	auto icon = isLocked ? &lockedIcon : &unlockedIcon;
	if (l.lock.width())
		icon->paint(painter, l.lock); /* Device is live, show the lock/unlock icon */
	if (l.status.width())
		disconnectedIcon.paint(painter, l.status); /* Device is disconnected, show '?' icon */

	/* Finally, render the text in the space remaining */
	style->drawItemText(painter, l.text, opt.displayAlignment, opt.palette, true, opt.text);
}

bool PTZDeviceListDelegate::editorEvent(QEvent *event, QAbstractItemModel *model, const QStyleOptionViewItem &option,
					const QModelIndex &index)
{
	if (!event || !model || !index.isValid())
		return false;

	/* Fill in the text and font like paint() does, or some themes give a
	 * layout that doesn't match what is on screen */
	QStyleOptionViewItem opt(option);
	initStyleOption(&opt, index);
	const CellLayout l = layoutCell(index, opt);
	QMouseEvent *mouseEvent = nullptr;
	QPoint pos;

	switch (event->type()) {
	case QEvent::MouseButtonRelease:
		mouseEvent = static_cast<QMouseEvent *>(event);
		pos = mouseEvent->pos();
		if (mouseEvent->button() == Qt::LeftButton && l.lock.contains(pos)) {
			bool isLocked = index.data(PTZListModel::IsLockedRole).toBool();
			model->setData(index, !isLocked, PTZListModel::IsLockedRole);
			return true;
		}
		break;
	case QEvent::MouseButtonDblClick:
		mouseEvent = static_cast<QMouseEvent *>(event);
		pos = mouseEvent->pos();
		/* Anywhere on the row except the padlock, which has its own click */
		if (mouseEvent->button() == Qt::LeftButton && !l.lock.contains(pos)) {
			ptz_settings_show(index);
			return true;
		}
		break;
	default:
		break;
	}
	return QStyledItemDelegate::editorEvent(event, model, option, index);
}

bool PTZDeviceListDelegate::helpEvent(QHelpEvent *event, QAbstractItemView *view, const QStyleOptionViewItem &option,
				      const QModelIndex &index)
{
	if (!event || !view || !index.isValid())
		return false;

	QStyleOptionViewItem opt(option);
	initStyleOption(&opt, index);
	const CellLayout l = layoutCell(index, opt);
	const QPoint pos = event->pos();

	if (l.lock.contains(pos)) {
		bool isLocked = index.data(PTZListModel::IsLockedRole).toBool();
		auto tooltip = isLocked ? obs_module_text("PTZ.Dock.Lock.Description")
					: obs_module_text("PTZ.Dock.Unlock.Description");
		QToolTip::showText(event->globalPos(), tooltip, view);
		return true;
	}

	if (l.status.contains(pos)) {
		QToolTip::showText(event->globalPos(), obs_module_text("PTZ.Device.Status.Disconnected"), view);
		return true;
	}

	return QStyledItemDelegate::helpEvent(event, view, option, index);
}

/*
 * Hall additions
 */
PTZDevice *PTZControls::currentDevice()
{
	return ptzDeviceList.getDevice(ui->cameraList->currentIndex());
}

void PTZControls::setOperatorMode(bool enable)
{
	operator_mode = enable;
	/* Operators pick shots by scene; the preset list stays available to
	 * whoever sets things up by turning operator mode off */
	ui->presetListView->setVisible(!enable);
	ui->actionPresetAdd->setVisible(!enable);
	ui->actionPresetMoveUp->setVisible(!enable);
	ui->actionPresetMoveDown->setVisible(!enable);
}

void PTZControls::setupFramingUi()
{
	framingRow = new QWidget(this);
	auto *row = new QHBoxLayout(framingRow);
	row->setContentsMargins(0, 0, 0, 0);
	framingCheck = new QCheckBox(obs_module_text("PTZ.Framing.Enable"), framingRow);
	framingCheck->setToolTip(obs_module_text("PTZ.Framing.Enable.Tooltip"));
	framingLabel = new QLabel(framingRow);
	framingLabel->setWordWrap(true);
	framingLabel->setTextFormat(Qt::PlainText);
	framingLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	row->addWidget(framingCheck);
	row->addWidget(framingLabel, 1);
	framingRow->hide();
	if (layout())
		layout()->addWidget(framingRow);
	connect(framingCheck, &QCheckBox::toggled, this, [this](bool on) {
		if (auto *mgr = ptzframe::FramingManager::instance()) {
			mgr->setEnabled(on);
			SaveConfig();
		}
	});
	if (auto *mgr = ptzframe::FramingManager::instance()) {
		connect(mgr, &ptzframe::FramingManager::settingsChanged, this, &PTZControls::updateFramingUi);
		/* Controllers are attached a moment after the camera is created */
		connect(mgr, &ptzframe::FramingManager::controllerAttached, this, [this](PTZDevice *ptz) {
			if (ptz && ptz == currentDevice())
				attachFramingUi(ptz);
		});
	}
}

void PTZControls::attachFramingUi(PTZDevice *ptz)
{
	for (const auto &c : framing_connections)
		disconnect(c);
	framing_connections.clear();
	auto *mgr = ptzframe::FramingManager::instance();
	auto *framing = mgr ? mgr->controllerFor(ptz) : nullptr;
	if (framing) {
		framing_connections << connect(framing, &ptzframe::FramingController::statusChanged, this,
					       &PTZControls::updateFramingUi);
		framing_connections << connect(framing, &ptzframe::FramingController::referenceSaved, this,
					       [this](int, bool, const QString &message) {
						       showNotice(message.toHtmlEscaped());
						       SaveConfig();
					       });
	}
	updateFramingUi();
}

void PTZControls::updateFramingUi()
{
	if (!framingRow)
		return;
	auto *mgr = ptzframe::FramingManager::instance();
	auto *framing = mgr && mgr->modelLoaded() ? mgr->controllerFor(currentDevice()) : nullptr;
	framingRow->setVisible(framing != nullptr);
	if (!framing)
		return;
	{
		QSignalBlocker block(framingCheck);
		framingCheck->setChecked(mgr->settings().enabled);
	}
	framingLabel->setText(framing->statusText());
}

void PTZControls::showNotice(const QString &html)
{
	noticeLabel->setText(html);
	noticeLabel->show();
	noticeTimer.start(10000);
}

void PTZControls::onPresetAutosaved(int preset_id)
{
	auto ptz = qobject_cast<PTZDevice *>(sender());
	if (!ptz)
		return;
	notice_ptz = ptz;
	notice_preset = preset_id;
	QString name = ptz->presetName(preset_id).toHtmlEscaped();
	QString text = QString(obs_module_text("PTZ.Notice.Autosaved")).arg(name);
	if (ptz->canUndoAutosave(preset_id))
		text += QString(" <a href=\"undo\">%1</a>").arg(obs_module_text("PTZ.Notice.Undo"));
	showNotice(text);
}

void PTZControls::openCalibrate(PTZDevice *ptz, int preset_id)
{
	if (!ptz)
		return;
	/* The Camera colour dock does the calibration now. The colour app's
	 * page address is only used if the dock is missing */
	if (ColorDock *dock = ColorDock::instance()) {
		dock->calibrate(ptz, preset_id);
		return;
	}
	if (ptz->calibrateUrl().isEmpty())
		return;
	QUrl url(ptz->calibrateUrl());
	/* Tell the colour app which camera and shot this is, so it can send
	 * the finished LUT back to the right place */
	QUrlQuery q(url);
	q.addQueryItem("obs_camera", ptz->objectName());
	if (preset_id >= 0) {
		q.addQueryItem("obs_preset", QString::number(preset_id));
		q.addQueryItem("obs_preset_name", ptz->presetName(preset_id));
	}
	url.setQuery(q);
	QDesktopServices::openUrl(url);
}

void PTZControls::runDriftCheck(bool quiet_when_clean)
{
	QList<QPointer<PTZDevice>> devices;
	for (auto name : ptzDeviceList.getDeviceNames()) {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		/* A camera whose colour is being set up is changed on purpose */
		if (ptz && ptz->calibrationLeased())
			continue;
		if (ptz && !ptz->expectedPicture().isEmpty() && !ptz->pictureControls().isEmpty()) {
			ptz->refreshPicture();
			devices << ptz;
		}
	}
	if (devices.isEmpty()) {
		if (!quiet_when_clean)
			QMessageBox::information(this, obs_module_text("PTZ.Drift.Title"),
						 obs_module_text("PTZ.Picture.NoProfile"));
		return;
	}
	/* Give the cameras a moment to answer, then compare */
	QTimer::singleShot(3000, this, [this, devices, quiet_when_clean]() {
		QStringList report;
		QList<QPointer<PTZDevice>> drifted;
		for (auto ptz : devices) {
			if (!ptz || ptz->calibrationLeased())
				continue;
			auto drift = ptz->pictureDrift();
			if (drift.isEmpty())
				continue;
			drifted << ptz;
			QString source;
			ptz->expectedPicture(&source);
			QString heading = source.isEmpty() ? ptz->objectName()
							   : QString("%1 (%2)").arg(ptz->objectName(), source);
			report << "<b>" + heading.toHtmlEscaped() + "</b>";
			for (const auto &d : drift)
				report << QString("&nbsp;&nbsp;%1: %2 → %3")
						  .arg(d.label.toHtmlEscaped(), d.actual.toHtmlEscaped(),
						       d.expected.toHtmlEscaped());
		}
		if (drifted.isEmpty()) {
			if (!quiet_when_clean)
				QMessageBox::information(this, obs_module_text("PTZ.Drift.Title"),
							 obs_module_text("PTZ.Picture.NoDrift"));
			return;
		}
		auto box = new QMessageBox(QMessageBox::Warning, obs_module_text("PTZ.Drift.Title"),
					   QString(obs_module_text("PTZ.Drift.Text")).arg(report.join("<br>")),
					   QMessageBox::NoButton, this);
		box->setTextFormat(Qt::RichText);
		auto fix = box->addButton(obs_module_text("PTZ.Drift.Fix"), QMessageBox::AcceptRole);
		box->addButton(obs_module_text("PTZ.Drift.Ignore"), QMessageBox::RejectRole);
		box->setAttribute(Qt::WA_DeleteOnClose);
		connect(box, &QMessageBox::buttonClicked, this, [fix, drifted](QAbstractButton *b) {
			if (b != static_cast<QAbstractButton *>(fix))
				return;
			for (auto ptz : drifted)
				if (ptz && !ptz->calibrationLeased())
					ptz->applyPicture(ptz->expectedPicture());
		});
		box->open();
	});
}
