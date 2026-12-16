/* Camera colour calibration - one calibration of one camera and shot
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See color-session.hpp.
 */
#include "color-session.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QSaveFile>
#include <QThreadPool>
#include <cmath>
#include <cstring>
#include <mutex>
#include "color-filter.hpp"
#include "ptz-device.hpp"
#include "ptz.h"

struct ColorSession::Life {
	std::mutex mutex;
	ColorSession *self = nullptr;
};

namespace {

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

OBSSourceAutoRelease camera_source(PTZDevice *ptz)
{
	if (!ptz)
		return OBSSourceAutoRelease();
	return OBSSourceAutoRelease(obs_get_source_by_name(QT_TO_UTF8(ptz->objectName())));
}

QImage frame_to_image(const CapturedFrame &f)
{
	if (f.width <= 0 || f.height <= 0 || f.data.size() < (size_t)f.stride * (size_t)f.height)
		return QImage();
	/* Alpha is ignored: RGBX for RGBA bytes; RGB32 is B,G,R,X in memory on
	 * little-endian machines (every OBS platform) */
	QImage::Format fmt = f.format == ptzcolor::PixelFormat::BGRA8 ? QImage::Format_RGB32 : QImage::Format_RGBX8888;
	QImage view(f.data.data(), f.width, f.height, f.stride, fmt);
	return view.copy();
}

bool quad_is_empty(const ptzcolor::Quad &q)
{
	for (const auto &p : q)
		if (p.x != 0.0 || p.y != 0.0)
			return false;
	return true;
}

bool quad_inside(const ptzcolor::Quad &q, int w, int h)
{
	for (const auto &p : q)
		if (p.x < 0.0 || p.y < 0.0 || p.x > w - 1.0 || p.y > h - 1.0)
			return false;
	return true;
}

QString safe_file_part(const QString &s)
{
	QString out;
	for (QChar c : s) {
		if (c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_'))
			out += c;
		else
			out += QLatin1Char('_');
	}
	return out.isEmpty() ? QStringLiteral("camera") : out;
}

QJsonValue json_value(const std::string &json)
{
	QJsonParseError err;
	QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(json), &err);
	if (err.error != QJsonParseError::NoError)
		return QJsonValue();
	if (doc.isObject())
		return doc.object();
	if (doc.isArray())
		return doc.array();
	return QJsonValue();
}

/* Results of the worker jobs */
struct ReadJob {
	ptzcolor::ReadResult reading;
	ptzcolor::Model model;
	ptzcolor::Evaluation evaluation;
	ptzcolor::Advice advice;
	bool close = false;
};

struct VerifyJob {
	bool ok = false;
	ptzcolor::Evaluation evaluation;
};

} // namespace

/* Posts `fn` to the session's thread while it is alive. Called from worker
 * threads; the lock makes the liveness check and the post atomic with
 * respect to the destructor. Qt drops events posted to a deleted object */
template<class F> void ColorSession::postBack(const std::shared_ptr<Life> &life, F &&fn)
{
	std::lock_guard<std::mutex> lock(life->mutex);
	if (life->self)
		QMetaObject::invokeMethod(life->self, std::forward<F>(fn), Qt::QueuedConnection);
}

ColorSession::ColorSession(QObject *parent) : QObject(parent), m_life(std::make_shared<Life>())
{
	qRegisterMetaType<ptzcolor::Quad>();
	m_life->self = this;
}

ColorSession::~ColorSession()
{
	std::lock_guard<std::mutex> lock(m_life->mutex);
	m_life->self = nullptr;
}

PTZDevice *ColorSession::device() const
{
	return m_device;
}

bool ColorSession::isBusy() const
{
	return m_state == State::Capturing || m_state == State::Reading || m_state == State::Saving ||
	       m_state == State::Verifying;
}

bool ColorSession::canSaveForShot() const
{
	return m_device && m_presetId >= 0 && presetExists(m_device, m_presetId);
}

QString ColorSession::cameraName() const
{
	return m_device ? m_device->objectName() : QString();
}

QString ColorSession::shotName() const
{
	if (!m_device || m_presetId == AllShots)
		return text("PTZ.Colour.Shot.All");
	QString name = m_device->presetName((size_t)m_presetId);
	if (name.isEmpty())
		name = QString(obs_module_text("PTZ.Colour.Shot.Numbered")).arg(m_presetId + 1);
	return name;
}

bool ColorSession::cameraIsLive() const
{
	return m_device && m_device->isLive();
}

bool ColorSession::start(PTZDevice *ptz, int preset_id)
{
	m_generation++;
	m_device = ptz;
	m_presetId = (ptz && preset_id >= 0 && presetExists(ptz, preset_id)) ? preset_id : AllShots;
	m_frame.reset();
	m_image = QImage();
	m_quad = ptzcolor::Quad{};
	m_reading = ptzcolor::ReadResult();
	m_model = ptzcolor::Model();
	m_evaluation = ptzcolor::Evaluation();
	m_advice = ptzcolor::Advice();
	m_close = false;
	m_hasResult = false;
	m_saved = false;
	m_lutPath.clear();
	m_verification.reset();
	m_quadFraction = savedQuad(ptz, m_presetId);
	m_stable = State::Idle;
	setState(State::Idle);

	OBSSourceAutoRelease source = camera_source(ptz);
	if (!source) {
		emit error(text("PTZ.Colour.Error.NoSource"));
		return false;
	}
	/* Make sure the filter is there and first. A filter that had to be
	 * added gets the model the current shot should have (usually none),
	 * which is what a preset recall would have set anyway */
	OBSSourceAutoRelease existing = ptz_color_filter_find(source);
	OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
	if (!existing && filter)
		ptz_color_filter_set_model(filter, modelJsonForShot(ptz, ptz->lastRecalledPreset()).toStdString());
	emit started();
	return true;
}

bool ColorSession::capture()
{
	if (m_state != State::Idle && m_state != State::PlaceCorners && m_state != State::ShowResult)
		return false;
	return beginCapture(false);
}

bool ColorSession::beginCapture(bool for_verify)
{
	m_stable = m_state;
	OBSSourceAutoRelease source = camera_source(m_device);
	if (!source) {
		fail("PTZ.Colour.Error.NoSource");
		return false;
	}
	OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
	if (!filter) {
		fail("PTZ.Colour.Error.NoFrame");
		return false;
	}
	/* A turned-off filter never sees a frame. Turning it back on here
	 * would also switch its correction on, so ask the operator to */
	if (!obs_source_enabled(filter)) {
		fail("PTZ.Colour.Error.FilterOff");
		return false;
	}
	quint64 gen = ++m_generation;
	setState(for_verify ? State::Verifying : State::Capturing);
	QPointer<ColorSession> self(this);
	ptz_color_filter_request_capture(filter, [self, gen, for_verify](std::shared_ptr<CapturedFrame> frame) {
		if (!self || self->m_generation != gen)
			return;
		self->onCaptured(std::move(frame), for_verify);
	});
	return true;
}

void ColorSession::onCaptured(std::shared_ptr<CapturedFrame> frame, bool for_verify)
{
	if (!frame || frame->width <= 0 || frame->height <= 0) {
		fail("PTZ.Colour.Error.NoFrame");
		return;
	}
	QImage image = frame_to_image(*frame);
	if (image.isNull()) {
		fail("PTZ.Colour.Error.NoFrame");
		return;
	}
	m_frame = frame;
	m_image = image;
	emit frameReady(m_image);

	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_chartId);
	if (!chart)
		chart = &ptzcolor::defaultChart();

	if (!for_verify) {
		/* Corners: keep the current ones if they still fit this frame, else
		 * the saved ones, else a centred default */
		if (quad_is_empty(m_quad) || !quad_inside(m_quad, frame->width, frame->height)) {
			ptzcolor::Quad q = centredQuad(frame->width, frame->height, *chart);
			if (m_quadFraction) {
				ptzcolor::Quad f = *m_quadFraction;
				for (auto &p : f) {
					p.x *= frame->width;
					p.y *= frame->height;
				}
				if (quad_inside(f, frame->width, frame->height))
					q = f;
			}
			m_quad = q;
		}
		m_hasResult = false;
		m_saved = false;
		m_verification.reset();
		setState(State::PlaceCorners);
		emit quadChanged(m_quad);
		return;
	}

	/* Verify: sample the fresh frame where the card was found and evaluate
	 * the current model on it in software. The program picture is never
	 * read back, so this works the same while live */
	quint64 gen = m_generation;
	auto life = m_life;
	ptzcolor::Quad quad = m_reading.quad;
	ptzcolor::Model model = m_model;
	workerPool()->start([life, gen, frame, quad, model, chart]() {
		auto job = std::make_shared<VerifyJob>();
		ptzcolor::SampleResult s = ptzcolor::samplePatches(frame->view(), quad, *chart);
		/* Most of the card must be in the picture for the check to mean
		 * anything */
		job->ok = s.patches.size() * 2 >= chart->patches.size() && !s.patches.empty();
		if (job->ok)
			job->evaluation = ptzcolor::evaluate(s.patches, model);
		postBack(life, [life, gen, job]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen)
				return;
			if (!job->ok) {
				self->fail("PTZ.Colour.Error.Outside");
				return;
			}
			self->m_verification = job->evaluation;
			self->setState(State::ShowResult);
			emit self->verified();
		});
	});
}

void ColorSession::setQuad(const ptzcolor::Quad &quad)
{
	if (m_state != State::PlaceCorners && m_state != State::ShowResult && m_state != State::Idle)
		return;
	m_quad = quad;
	if (m_state == State::ShowResult)
		setState(State::PlaceCorners);
	emit quadChanged(m_quad);
}

void ColorSession::setChart(const std::string &chart_id)
{
	if (ptzcolor::findChart(chart_id))
		m_chartId = chart_id;
}

void ColorSession::setMode(ptzcolor::FitMode mode)
{
	m_mode = mode;
}

void ColorSession::setCurrentKelvin(std::optional<double> kelvin)
{
	m_kelvin = kelvin;
}

bool ColorSession::read()
{
	if ((m_state != State::PlaceCorners && m_state != State::ShowResult) || !m_frame)
		return false;
	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_chartId);
	if (!chart)
		chart = &ptzcolor::defaultChart();
	m_stable = m_state;
	quint64 gen = ++m_generation;
	setState(State::Reading);

	auto life = m_life;
	auto frame = m_frame;
	ptzcolor::Quad quad = m_quad;
	ptzcolor::FitMode mode = m_mode;
	std::optional<double> kelvin = m_kelvin;
	workerPool()->start([life, gen, frame, quad, chart, mode, kelvin]() {
		auto job = std::make_shared<ReadJob>();
		job->reading = ptzcolor::readRegion(frame->view(), quad, *chart);
		if (job->reading.ok && !job->reading.measured.empty()) {
			job->model = ptzcolor::fit(job->reading.measured, mode);
			job->evaluation = ptzcolor::evaluate(job->reading.measured, job->model);
			job->advice = ptzcolor::cameraAdvice(job->reading.measured, kelvin);
			job->close = ptzcolor::isClose(job->advice.facts);
		}
		postBack(life, [life, gen, job]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen)
				return;
			if (!job->reading.ok || job->reading.measured.empty()) {
				self->m_stable = State::PlaceCorners;
				self->fail("PTZ.Colour.Error.Outside");
				return;
			}
			self->m_reading = job->reading;
			self->m_model = job->model;
			self->m_evaluation = job->evaluation;
			self->m_advice = job->advice;
			self->m_close = job->close;
			self->m_hasResult = true;
			self->m_saved = false;
			self->m_lutPath.clear();
			self->m_verification.reset();
			/* Same corners, in the order the card was really held */
			self->m_quad = job->reading.quad;
			self->setState(State::ShowResult);
			emit self->quadChanged(self->m_quad);
			emit self->resultReady();
		});
	});
	return true;
}

bool ColorSession::saveForShot()
{
	if (m_presetId < 0)
		return false;
	if (m_state == State::ShowResult && !canSaveForShot()) {
		emit error(text(m_device ? "PTZ.Colour.Error.ShotGone" : "PTZ.Colour.Error.CameraGone"));
		return false;
	}
	return save(true);
}

bool ColorSession::saveAsDefault()
{
	return save(false);
}

bool ColorSession::save(bool for_shot)
{
	if (m_state != State::ShowResult || !m_hasResult || !m_device)
		return false;

	/* <config>/luts/<camera>__p<id>__<time>.cube */
	QString dir;
	if (char *p = obs_module_config_path("luts")) {
		dir = QString::fromUtf8(p);
		bfree(p);
	}
	QString file = QStringLiteral("%1__%2__%3.cube")
			       .arg(safe_file_part(m_device->objectName()),
				    for_shot ? QStringLiteral("p%1").arg(m_presetId) : QStringLiteral("default"),
				    QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
	QString path = dir.isEmpty() ? QString() : QDir(dir).filePath(file);

	m_stable = State::ShowResult;
	quint64 gen = ++m_generation;
	setState(State::Saving);

	auto life = m_life;
	ptzcolor::Model model = m_model;
	workerPool()->start([life, gen, model, path, dir, for_shot]() {
		bool ok = false;
		if (!path.isEmpty() && QDir().mkpath(dir)) {
			std::string cube = ptzcolor::cubeText(model);
			QSaveFile f(path);
			if (f.open(QIODevice::WriteOnly)) {
				ok = f.write(cube.data(), (qint64)cube.size()) == (qint64)cube.size();
				ok = f.commit() && ok;
			}
		}
		postBack(life, [life, gen, for_shot, ok, path]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen)
				return;
			self->finishSave(for_shot, ok, path);
		});
	});
	return true;
}

void ColorSession::finishSave(bool for_shot, bool file_ok, const QString &path)
{
	PTZDevice *ptz = m_device;
	if (!ptz) {
		fail("PTZ.Colour.Error.CameraGone");
		return;
	}
	if (for_shot && !presetExists(ptz, m_presetId)) {
		fail("PTZ.Colour.Error.ShotGone");
		return;
	}
	if (!file_ok)
		blog(LOG_WARNING, "[obs-ptz] could not write colour file '%s'; the fix is saved without it",
		     QT_TO_UTF8(path));
	QString lut_path = file_ok ? path : QString();

	QString model_json = QString::fromStdString(m_model.toJson());

	/* Corners as fractions of the frame, so they survive a resolution change */
	ptzcolor::Quad frac = m_reading.quad;
	if (m_frame && m_frame->width > 0 && m_frame->height > 0) {
		for (auto &p : frac) {
			p.x /= m_frame->width;
			p.y /= m_frame->height;
		}
	}
	QString quad_json = QString::fromStdString(ptzcolor::quadToJson(frac));

	if (for_shot) {
		QJsonObject calib;
		calib["at"] = (double)QDateTime::currentSecsSinceEpoch();
		calib["chart"] = QString::fromStdString(m_chartId);
		calib["mode"] = QString::fromUtf8(ptzcolor::fitModeName(m_mode));
		calib["score"] = m_reading.score;
		calib["de_before"] = m_evaluation.deBeforeMean;
		calib["de_after"] = m_evaluation.deAfterMean;
		calib["de_after_max"] = m_evaluation.deAfterMax;
		calib["facts"] = json_value(m_advice.facts.toJson());
		calib["measured"] = json_value(ptzcolor::measuredToJson(m_reading.measured));
		calib["lut_path"] = lut_path;
		QVariantMap m;
		m["color_model_json"] = model_json;
		m["calib_json"] = QString::fromUtf8(QJsonDocument(calib).toJson(QJsonDocument::Compact));
		m["chart_quad_json"] = quad_json;
		ptz->presets()->updatePreset((size_t)m_presetId, m);
	} else {
		ptz->setColorModelDefaultJson(model_json);
		ptz->setColorChartQuadJson(quad_json);
	}

	/* Put the fix on the camera now if it is the one for the current shot
	 * (the same decision a recall makes, so an older per-shot LUT this
	 * plugin loaded is taken off and two fixes never stack) */
	ptz->reapplyColour();
	int current = ptz->lastRecalledPreset();
	if (!lut_path.isEmpty() && modelJsonForShot(ptz, current) == model_json) {
		OBSSourceAutoRelease source = camera_source(ptz);
		OBSSourceAutoRelease filter = source ? ptz_color_filter_find(source) : nullptr;
		if (filter)
			ptz_color_filter_set_export_path(filter, lut_path.toStdString());
	}

	/* Writes the plugin config (save callback) and the filter settings */
	obs_frontend_save();

	m_saved = true;
	m_lutPath = lut_path;
	m_stable = State::ShowResult;
	setState(State::ShowResult);
	emit saved(for_shot);
}

bool ColorSession::verify()
{
	if (m_state != State::ShowResult || !m_hasResult)
		return false;
	return beginCapture(true);
}

void ColorSession::cancel()
{
	m_generation++;
	m_stable = State::Idle;
	setState(State::Idle);
}

void ColorSession::fail(const char *locale_key)
{
	State back = m_stable;
	if (back == State::Capturing || back == State::Reading || back == State::Saving || back == State::Verifying)
		back = State::Idle;
	setState(back);
	emit error(text(locale_key));
}

ptzcolor::Accuracy ColorSession::accuracy() const
{
	return ptzcolor::accuracyFromDeltaE(m_evaluation.deAfterMean);
}

ptzcolor::Accuracy ColorSession::accuracyBefore() const
{
	return ptzcolor::accuracyFromDeltaE(m_evaluation.deBeforeMean);
}

QString ColorSession::modelJsonForShot(PTZDevice *ptz, int preset_id)
{
	if (!ptz)
		return QString();
	QString json = presetModelJson(ptz, preset_id);
	if (!json.isEmpty())
		return json;
	/* A .cube picked for this very shot is more specific than the camera's
	 * default fix: that shot keeps its .cube (Apply LUT filter) */
	if (preset_id >= 0 && presetExists(ptz, preset_id) && !ptz->presetLut(preset_id).isEmpty())
		return QString();
	return ptz->colorModelDefaultJson();
}

QString ColorSession::presetModelJson(PTZDevice *ptz, int preset_id)
{
	if (!ptz || preset_id < 0 || !presetExists(ptz, preset_id))
		return QString();
	return ptz->presets()->presetProperty((size_t)preset_id, "color_model_json").toString();
}

QString ColorSession::presetCalibJson(PTZDevice *ptz, int preset_id)
{
	if (!ptz || preset_id < 0 || !presetExists(ptz, preset_id))
		return QString();
	return ptz->presets()->presetProperty((size_t)preset_id, "calib_json").toString();
}

std::optional<ptzcolor::Quad> ColorSession::savedQuad(PTZDevice *ptz, int preset_id)
{
	if (!ptz)
		return std::nullopt;
	QString json;
	if (preset_id >= 0 && presetExists(ptz, preset_id))
		json = ptz->presets()->presetProperty((size_t)preset_id, "chart_quad_json").toString();
	if (json.isEmpty())
		json = ptz->colorChartQuadJson();
	ptzcolor::Quad q{};
	if (json.isEmpty() || !ptzcolor::quadFromJson(json.toStdString(), &q))
		return std::nullopt;
	for (const auto &p : q) {
		if (!std::isfinite(p.x) || !std::isfinite(p.y) || p.x < 0.0 || p.y < 0.0 || p.x > 1.0 || p.y > 1.0)
			return std::nullopt;
	}
	return q;
}

void ColorSession::clearShot(PTZDevice *ptz, int preset_id)
{
	if (!ptz || preset_id < 0 || !presetExists(ptz, preset_id))
		return;
	QVariantMap m;
	m["color_model_json"] = QString();
	m["calib_json"] = QString();
	ptz->presets()->updatePreset((size_t)preset_id, m);
	if (ptz->lastRecalledPreset() == preset_id)
		ptz->reapplyColour();
	obs_frontend_save();
}

int ColorSession::olderCorrectionCount(PTZDevice *ptz)
{
	return ptz ? (int)ptz->handPickedLutFilters(false).size() : 0;
}

int ColorSession::replaceOlderCorrection()
{
	PTZDevice *ptz = m_device;
	return ptz ? (int)ptz->handPickedLutFilters(true).size() : 0;
}

ptzcolor::Quad ColorSession::centredQuad(int width, int height, const ptzcolor::ChartDef &chart)
{
	ptzcolor::Quad q{};
	if (width <= 0 || height <= 0)
		return q;
	double cols = std::max(1, chart.columns());
	double rows = std::max(1, chart.rows);
	double h = height * 0.5;
	double w = h * cols / rows;
	if (w > width * 0.9) {
		w = width * 0.9;
		h = w * rows / cols;
	}
	double x0 = (width - w) / 2.0;
	double y0 = (height - h) / 2.0;
	q[0] = {x0, y0};
	q[1] = {x0 + w, y0};
	q[2] = {x0 + w, y0 + h};
	q[3] = {x0, y0 + h};
	return q;
}

QThreadPool *ColorSession::workerPool()
{
	/* Not the global pool: this one can be waited for at unload without
	 * waiting for other plugins' work */
	static QThreadPool pool;
	return &pool;
}

void ColorSession::waitForWorkers()
{
	workerPool()->waitForDone();
}

extern "C" void ptz_unload_color(void)
{
	ColorSession::waitForWorkers();
}

bool ColorSession::presetExists(PTZDevice *ptz, int preset_id)
{
	if (!ptz || preset_id < 0)
		return false;
	PTZPresetListModel *model = ptz->presets();
	for (int row = 0; row < model->rowCount(); row++) {
		if (model->getPresetId(model->index(row, 0)) == preset_id)
			return true;
	}
	return false;
}

void ColorSession::setState(State s)
{
	if (m_state == s)
		return;
	m_state = s;
	emit stateChanged(s);
}
