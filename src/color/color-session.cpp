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
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include "calib-lease.hpp"
#include "color-filter.hpp"
#include "phone/phone-bridge.hpp"
#include "ptz-device.hpp"
#include "ptz.h"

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

bool same_quad(const ptzcolor::Quad &a, const ptzcolor::Quad &b)
{
	for (size_t k = 0; k < a.size(); k++)
		if (a[k].x != b[k].x || a[k].y != b[k].y)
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
	std::string chartId; /* the chart that was read */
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

/* Live search: a frame about every 1.2 s, "slow" after about 12 s, and
 * this many frames in a row without a picture end the search */
constexpr int kDetectIntervalMs = 1200;
constexpr qint64 kDetectSlowMs = 12000;
constexpr int kDetectNoFrameLimit = 2;

/* The chart the shot was last calibrated with ("" if none or unknown) */
std::string last_calibrated_chart(PTZDevice *ptz, int preset_id)
{
	QString json = ColorSession::presetCalibJson(ptz, preset_id);
	if (json.isEmpty())
		return std::string();
	QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
	if (!doc.isObject())
		return std::string();
	std::string id = doc.object().value(QStringLiteral("chart")).toString().toStdString();
	return ptzcolor::findChart(id) ? id : std::string();
}

/* Session-only reason: the picked chart was not found but another one was */
constexpr const char *kWrongChart = "wrong_chart";

/* A grid that did not match the card is only blamed on the card when a
 * card is likely there: found earlier in this search, or a match close to
 * good enough. Bookshelves, tiles and an empty room also give grids that
 * do not match, and the operator may not be holding the card up yet */
constexpr double kNearlyCard = 0.3;

ColorSession::DetectHint hint_for_reason(const std::string &reason, bool card_seen)
{
	using H = ColorSession::DetectHint;
	if (reason == "partly_outside")
		return H::PartlyOutside;
	if (reason == "too_small")
		return H::TooSmall;
	if (reason == "shine")
		return H::Colours;
	if (reason == kWrongChart)
		return H::WrongSide;
	if (reason == "colour_mismatch")
		return card_seen ? H::Colours : H::NotFound;
	if (reason == "invalid_image")
		return H::NoPicture;
	return H::NotFound; /* no_candidates, no_lattice, anything new */
}

} // namespace

QImage ColorSession::imageFromFrame(const CapturedFrame &frame)
{
	return frame_to_image(frame);
}

ColorSession::ColorSession(QObject *parent) : QObject(parent), m_life(std::make_shared<Life>())
{
	qRegisterMetaType<ptzcolor::Quad>();
	m_life->self = this;
	m_detectTimer = new QTimer(this);
	m_detectTimer->setInterval(kDetectIntervalMs);
	connect(m_detectTimer, &QTimer::timeout, this, &ColorSession::detectTick);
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
	       m_state == State::Verifying || m_state == State::Applying || m_state == State::Remeasuring;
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
	/* A new calibration: the previous one's camera steps end here (the
	 * lease is given back; the camera keeps its current settings) */
	resetSuggestions();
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
	m_lastGoodFraction.reset();
	m_foundFrame.reset();
	m_foundImage = QImage();
	m_liveFrame.reset();
	m_detected.reset();
	resetDetect();
	m_detectImage = QImage();
	if (!m_chartKnown) {
		/* The corners page needs some grid before anything is found: the
		 * chart this shot was calibrated with last time, else the default
		 * (never the one a previous run happened to find). read() tries
		 * every chart for corners placed by hand anyway */
		std::string last = last_calibrated_chart(ptz, m_presetId);
		m_chartId = last.empty() ? ptzcolor::defaultChart().id : last;
	}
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
	/* Read the camera's picture settings now (inquiries only, never seen on
	 * air), so the white balance in Kelvin is the camera's real one by the
	 * time the card is read */
	if (!ptz->pictureControls().isEmpty())
		ptz->refreshPicture();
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
	/* m_quad and the result's corners are in pixels of the previous frame */
	if (m_frame)
		rescaleQuads(m_frame->width, m_frame->height, frame->width, frame->height);
	m_frame = frame;
	m_image = image;
	m_detected.reset(); /* another frame: corners are read the usual way */
	emit frameReady(m_image);

	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_chartId);
	if (!chart)
		chart = &ptzcolor::defaultChart();

	if (!for_verify) {
		/* Corners: keep the current ones (rescaled above if the frame size
		 * changed) if they fit this frame, else the last found or saved
		 * ones, else a centred default */
		if (quad_is_empty(m_quad) || !quad_inside(m_quad, frame->width, frame->height)) {
			ptzcolor::Quad q = centredQuad(frame->width, frame->height, *chart);
			/* The last found corners first, then the saved ones */
			for (const auto &frac : {m_lastGoodFraction, m_quadFraction}) {
				if (!frac)
					continue;
				ptzcolor::Quad f = fromFraction(*frac, frame->width, frame->height);
				if (quad_inside(f, frame->width, frame->height)) {
					q = f;
					break;
				}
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
	if (m_detected && !same_quad(quad, m_detected->quad))
		m_detected.reset(); /* corners moved by hand */
	m_quad = quad;
	if (m_state == State::ShowResult)
		setState(State::PlaceCorners);
	emit quadChanged(m_quad);
}

void ColorSession::setChart(const std::string &chart_id)
{
	if (ptzcolor::findChart(chart_id)) {
		m_chartId = chart_id;
		m_chartKnown = true;
	}
}

void ColorSession::setChartAutomatic()
{
	m_chartKnown = false;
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
	if ((m_state != State::PlaceCorners && m_state != State::ShowResult && m_state != State::Detecting) || !m_frame)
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
	/* The camera's own white balance setting, so a Kelvin tip shows real
	 * numbers; and the frame rate, for the flicker tip */
	if (m_device && m_device->confirmedPictureValue(QString::fromUtf8(ptzcolor::kKeyWbMode)))
		m_kelvin = kelvinFromCamera(m_device);
	std::optional<double> kelvin = m_kelvin;
	std::optional<double> fps = outputFps();
	/* Corners the detector found (and nobody moved): its patches, in the
	 * orientation it checked while leaving out clipped, covered and uneven
	 * patches. readRegion() would choose the orientation again by its own
	 * score, which a clipped or covered patch can mislead */
	std::optional<ptzcolor::DetectResult> detected;
	if (m_detected && same_quad(m_detected->quad, quad) && ptzcolor::findChart(m_detected->chartId))
		detected = m_detected;
	/* Corners placed by hand with "Any card": try every chart */
	const bool any_chart = !detected && !m_chartKnown;
	workerPool()->start([life, gen, frame, quad, chart, mode, kelvin, fps, detected, any_chart]() {
		auto job = std::make_shared<ReadJob>();
		if (detected) {
			const ptzcolor::ChartDef *found = ptzcolor::findChart(detected->chartId);
			job->chartId = found->id;
			job->reading.ok = true;
			job->reading.measured = detected->measured;
			job->reading.spots = ptzcolor::samplePatches(frame->view(), detected->quad, *found).spots;
			job->reading.quad = detected->quad;
			job->reading.order = detected->order;
			job->reading.score = detected->score;
		} else if (any_chart) {
			for (const ptzcolor::ChartDef &c : ptzcolor::charts()) {
				ptzcolor::ReadResult r = ptzcolor::readRegion(frame->view(), quad, c);
				if (r.ok && (!job->reading.ok || r.score < job->reading.score)) {
					job->reading = std::move(r);
					job->chartId = c.id;
				}
			}
		} else {
			job->chartId = chart->id;
			job->reading = ptzcolor::readRegion(frame->view(), quad, *chart);
		}
		if (job->reading.ok && !job->reading.measured.empty()) {
			job->model = ptzcolor::fit(job->reading.measured, mode);
			job->evaluation = ptzcolor::evaluate(job->reading.measured, job->model);
			job->advice = ptzcolor::cameraAdvice(job->reading.measured, kelvin, fps);
			job->close = ptzcolor::isClose(job->advice.facts);
		}
		const bool from_detector = detected.has_value();
		postBack(life, [life, gen, job, from_detector]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen)
				return;
			if (!job->reading.ok || job->reading.measured.empty()) {
				self->m_stable = State::PlaceCorners;
				self->fail("PTZ.Colour.Error.Outside");
				return;
			}
			self->m_chartId = job->chartId;
			self->m_reading = job->reading;
			self->m_model = job->model;
			self->m_evaluation = job->evaluation;
			self->m_advice = job->advice;
			self->m_close = job->close;
			self->m_hasResult = true;
			self->m_saved = false;
			self->m_lutPath.clear();
			self->m_verification.reset();
			self->m_readFromDetector = from_detector;
			/* Same corners, in the order the card was really held */
			self->m_quad = job->reading.quad;
			if (self->m_frame)
				self->m_lastGoodFraction =
					toFraction(self->m_quad, self->m_frame->width, self->m_frame->height);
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

	/* Corners as fractions of the frame, so they survive a resolution change.
	 * These are the corners that produced the result (found or dragged);
	 * the next calibration of this shot starts searching there */
	ptzcolor::Quad frac = m_reading.quad;
	if (m_frame)
		frac = toFraction(frac, m_frame->width, m_frame->height);
	m_quadFraction = frac;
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
	m_generation++; /* also drops a live search; setState stops its timer */
	/* Camera steps end; the lease is given back (a change being sent is
	 * not put back: the camera keeps what it has confirmed) */
	resetSuggestions();
	m_stable = State::Idle;
	setState(State::Idle);
}

void ColorSession::fail(const char *locale_key)
{
	State back = m_stable;
	if (back == State::Capturing || back == State::Reading || back == State::Saving || back == State::Verifying ||
	    back == State::Detecting)
		back = State::Idle;
	/* Camera steps: back to the card, or to the result once the lease is gone */
	if (back == State::Applying || back == State::Remeasuring)
		back = State::Suggesting;
	if (back == State::Suggesting && !holdsLease())
		back = m_hasResult ? State::ShowResult : State::Idle;
	m_busy = Busy::None;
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
	/* The phone page's threads stop first: they reach the dock */
	PhoneBridge::shutdownAll();
	/* Give every camera back (autosave and automatic moves resume) */
	CalibLease::releaseAll();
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
	if (s != State::Detecting) {
		m_detectTimer->stop();
		m_detectPaused = false;
	}
	m_state = s;
	/* Something happened: the camera stays held a while longer */
	if (holdsLease())
		restartIdle();
	updateMeasureLease(s);
	/* leaveCameraSteps(Keep) waited for a change to finish */
	if (m_leavePending && s != State::Applying && s != State::Reading)
		QTimer::singleShot(0, this, [this]() { finishPendingLeave(); });
	emit stateChanged(s);
}

/* ------------------------------------------------------------------ automatic chart finding */

ptzcolor::Quad ColorSession::toFraction(const ptzcolor::Quad &q, int w, int h)
{
	ptzcolor::Quad f = q;
	if (w <= 0 || h <= 0)
		return f;
	for (auto &p : f) {
		p.x /= w;
		p.y /= h;
	}
	return f;
}

ptzcolor::Quad ColorSession::fromFraction(const ptzcolor::Quad &q, int w, int h)
{
	ptzcolor::Quad f = q;
	for (auto &p : f) {
		p.x *= w;
		p.y *= h;
	}
	return f;
}

void ColorSession::rescaleQuads(int from_w, int from_h, int to_w, int to_h)
{
	if (from_w <= 0 || from_h <= 0 || (from_w == to_w && from_h == to_h))
		return;
	if (!quad_is_empty(m_quad))
		m_quad = fromFraction(toFraction(m_quad, from_w, from_h), to_w, to_h);
	if (m_hasResult) {
		m_reading.quad = fromFraction(toFraction(m_reading.quad, from_w, from_h), to_w, to_h);
		for (auto &kv : m_reading.spots) {
			kv.second.x = kv.second.x * to_w / from_w;
			kv.second.y = kv.second.y * to_h / from_h;
		}
	}
}

void ColorSession::resetDetect()
{
	m_tracker.reset();
	m_detectFound = false;
	m_detectQuad = ptzcolor::Quad{};
	m_detectChartId.clear();
	m_detectSlow = false;
	m_detectHint = DetectHint::None;
	m_detectNoFrame = 0;
}

bool ColorSession::startDetecting(int settle_ms)
{
	if (m_state == State::Detecting)
		return true;
	if (m_state != State::Idle && m_state != State::PlaceCorners && m_state != State::ShowResult)
		return false;
	if (!m_device) {
		emit error(text("PTZ.Colour.Error.CameraGone"));
		return false;
	}
	/* Errors while looking go back here (the hold page, or the result
	 * page for a retake) */
	m_stable = m_state;
	m_generation++; /* drops anything still running for the previous step */
	resetDetect();
	/* Frames of an earlier search are out of date (the camera, its
	 * settings or the light may have changed since): manual corners use
	 * this search's frames only. The last found corners stay, as the
	 * place to look first and the corners to start from */
	m_foundFrame.reset();
	m_foundImage = QImage();
	m_liveFrame.reset();
	m_detected.reset();
	m_detectSettleMs = std::max(0, settle_ms);
	m_detectSettleClock.start();
	m_detectClock.start();
	m_detectPaused = false;
	setState(State::Detecting);
	emit detectionUpdated();
	m_detectTimer->start();
	detectTick(); /* the first frame straight away */
	return true;
}

void ColorSession::setDetectPaused(bool paused)
{
	if (m_state != State::Detecting || paused == m_detectPaused)
		return;
	m_detectPaused = paused;
	if (paused) {
		m_detectTimer->stop();
		return;
	}
	/* Time hidden doesn't count towards "slow" */
	m_detectClock.restart();
	m_detectTimer->start();
	detectTick();
}

void ColorSession::detectTick()
{
	if (m_state != State::Detecting || m_detectPaused) {
		m_detectTimer->stop();
		return;
	}
	/* Never more than one frame or search at a time; a slow search just
	 * skips ticks */
	if (m_detectCaptureBusy || m_detectJobs > 0)
		return;
	OBSSourceAutoRelease source = camera_source(m_device);
	if (!source) {
		fail("PTZ.Colour.Error.NoSource");
		return;
	}
	OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
	if (!filter) {
		fail("PTZ.Colour.Error.NoFrame");
		return;
	}
	/* Same rule as capture(): turning it on would also switch its
	 * correction on, so the operator does that */
	if (!obs_source_enabled(filter)) {
		fail("PTZ.Colour.Error.FilterOff");
		return;
	}
	quint64 gen = m_generation;
	m_detectCaptureBusy = true;
	m_detectAskedSettled = m_detectSettleClock.isValid() && m_detectSettleClock.elapsed() >= m_detectSettleMs;
	QPointer<ColorSession> self(this);
	ptz_color_filter_request_capture(filter, [self, gen](std::shared_ptr<CapturedFrame> frame) {
		if (!self)
			return;
		/* Called exactly once per request, so the flag is always cleared */
		self->m_detectCaptureBusy = false;
		if (self->m_generation != gen || self->m_state != State::Detecting)
			return;
		self->onDetectFrame(std::move(frame));
	});
}

void ColorSession::onDetectFrame(std::shared_ptr<CapturedFrame> frame)
{
	QImage image = frame ? frame_to_image(*frame) : QImage();
	if (!frame || image.isNull()) {
		/* One missed frame can happen (a scene switch); several in a row
		 * means the camera isn't showing anywhere */
		if (++m_detectNoFrame >= kDetectNoFrameLimit)
			fail("PTZ.Colour.Error.NoFrame");
		return;
	}
	m_detectNoFrame = 0;
	m_liveFrame = frame;

	/* Search near the last found corners, else where the card was for
	 * this shot last time */
	std::optional<ptzcolor::Quad> hint;
	if (m_lastGoodFraction)
		hint = fromFraction(*m_lastGoodFraction, frame->width, frame->height);
	else if (m_quadFraction)
		hint = fromFraction(*m_quadFraction, frame->width, frame->height);
	std::vector<std::string> chart_ids;
	if (m_chartKnown)
		chart_ids.push_back(m_chartId);

	quint64 gen = m_generation;
	auto life = m_life;
	m_detectJobs++;
	workerPool()->start([life, gen, frame, image, hint, chart_ids]() {
		ptzcolor::DetectResult result;
		try {
			ptzcolor::DetectOptions opt;
			opt.chartIds = chart_ids;
			ptzcolor::Quad hint_quad{};
			if (hint) {
				hint_quad = *hint;
				opt.hint = &hint_quad;
			}
			result = ptzcolor::detectChart(frame->view(), opt);
			/* The picked chart did not match: is the other side up? */
			if (!result.found && result.reason == "colour_mismatch" && !chart_ids.empty()) {
				ptzcolor::DetectOptions any = opt;
				any.chartIds.clear();
				ptzcolor::DetectResult other = ptzcolor::detectChart(frame->view(), any);
				if (other.found &&
				    std::find(chart_ids.begin(), chart_ids.end(), other.chartId) == chart_ids.end())
					result.reason = kWrongChart;
			}
		} catch (...) {
			/* Always report back, or the search would never run again */
			result = ptzcolor::DetectResult();
			result.reason = "invalid_image";
		}
		postBack(life, [life, gen, result, frame, image]() {
			ColorSession *self = life->self;
			if (!self)
				return;
			self->m_detectJobs--;
			if (self->m_generation != gen || self->m_state != State::Detecting)
				return;
			self->onDetectResult(result, frame, image);
		});
	});
}

void ColorSession::onDetectResult(const ptzcolor::DetectResult &result, std::shared_ptr<CapturedFrame> frame,
				  const QImage &image)
{
	/* Only a chart we can read counts, and only the picked one when the
	 * operator chose it */
	bool found = result.found && ptzcolor::findChart(result.chartId) &&
		     (!m_chartKnown || result.chartId == m_chartId);
	ptzcolor::DetectResult r = result;
	if (!found) {
		r.found = false;
		if (r.reason.empty() || result.found)
			r.reason = result.found ? "colour_mismatch" : "no_candidates";
	}
	/* Found earlier in this search (before this result is counted) */
	const bool seen_before = m_tracker.hasQuad();
	/* Right after a recall the camera may still be moving or adjusting:
	 * show what is found, but only frames asked for after settling count
	 * towards "steady" */
	if (m_detectAskedSettled)
		m_tracker.push(r);
	else
		m_tracker.reset();

	m_detectImage = image;
	m_detectFound = found;
	if (found) {
		m_detectQuad = r.quad;
		m_detectChartId = r.chartId;
		m_foundFrame = frame;
		m_foundImage = image;
		m_lastGoodFraction = toFraction(r.quad, frame->width, frame->height);
		m_detectHint = DetectHint::HoldStill;
	} else {
		m_detectHint = hint_for_reason(r.reason, seen_before || m_foundFrame || r.confidence >= kNearlyCard);
	}
	bool steady = found && m_tracker.steady();
	if (!steady && m_detectClock.isValid() && m_detectClock.elapsed() >= kDetectSlowMs)
		m_detectSlow = true;
	emit detectionUpdated();
	if (!steady)
		return;

	/* Held steady: read the card on the frame it was found in, with the
	 * patches the detector read there */
	m_detectTimer->stop();
	m_frame = m_foundFrame;
	m_image = m_foundImage;
	m_quad = m_detectQuad;
	m_detected = r;
	if (!m_detectChartId.empty())
		m_chartId = m_detectChartId;
	m_hasResult = false;
	m_saved = false;
	m_verification.reset();
	emit frameReady(m_image);
	emit quadChanged(m_quad);
	if (!read()) {
		/* Should not happen; let the operator check the corners */
		m_stable = State::PlaceCorners;
		setState(State::PlaceCorners);
		emit quadChanged(m_quad);
	}
}

bool ColorSession::placeCornersManually()
{
	if (m_state != State::Detecting && m_state != State::Idle)
		return false;
	if (m_state == State::Detecting) {
		m_generation++; /* drop the search in flight */
		setState(State::Idle);
	}
	/* The frame the chart was last found in during this search (its
	 * corners fit it), else this search's newest frame, else take a
	 * picture first (the Phase 1 way). startDetecting() drops the frames
	 * of earlier searches */
	std::shared_ptr<CapturedFrame> frame = m_foundFrame ? m_foundFrame : m_liveFrame;
	QImage image;
	if (frame)
		image = frame == m_foundFrame ? m_foundImage : frame_to_image(*frame);
	if (!frame || image.isNull())
		return capture();

	if (!m_chartKnown && !m_detectChartId.empty())
		m_chartId = m_detectChartId;
	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_chartId);
	if (!chart)
		chart = &ptzcolor::defaultChart();
	m_frame = frame;
	m_image = image;
	m_detected.reset();
	ptzcolor::Quad q = centredQuad(frame->width, frame->height, *chart);
	for (const auto &frac : {m_lastGoodFraction, m_quadFraction}) {
		if (!frac)
			continue;
		ptzcolor::Quad f = fromFraction(*frac, frame->width, frame->height);
		if (quad_inside(f, frame->width, frame->height)) {
			q = f;
			break;
		}
	}
	m_quad = q;
	m_hasResult = false;
	m_saved = false;
	m_verification.reset();
	m_stable = State::PlaceCorners;
	emit frameReady(m_image);
	setState(State::PlaceCorners);
	emit quadChanged(m_quad);
	return true;
}

bool ColorSession::adjustCorners()
{
	if (m_state != State::ShowResult || !m_hasResult || !m_frame || m_image.isNull())
		return false;
	m_quad = m_reading.quad;
	m_stable = State::PlaceCorners;
	emit frameReady(m_image);
	setState(State::PlaceCorners);
	emit quadChanged(m_quad);
	return true;
}
