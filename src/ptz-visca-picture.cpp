/* Pan Tilt Zoom Controls - VISCA picture settings
 *
 * Command bytes follow the PTZOptics G2 VISCA command list, which matches
 * the menu ranges of the VHD V60 family. Sony's standard opcodes are tried
 * as alternatives where the two disagree. Values are raw camera codes.
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <QDateTime>
#include <qt-wrappers.hpp>
#include <obs-module.h>
#include "ptz-visca.hpp"

/* How long an inquiry reply that differs from a value just sent is taken as
 * read before the camera applied it, rather than as the camera's answer */
static const qint64 PIC_PENDING_GRACE_MS = 1000;

namespace {

enum PicEncoding { PIC_RAW, PIC_NIBBLES };

struct PicSpec {
	const char *key;
	QList<QByteArray> set; /* command templates, first is preferred */
	PicEncoding enc;
	int pos;               /* byte offset of the value in the command */
	int nibbles;           /* for PIC_NIBBLES: number of 0p bytes */
	QList<QByteArray> inq; /* empty when the camera can't report it */
};

const QList<PicSpec> &pic_specs()
{
	static const QList<PicSpec> specs = {
		{"ae_mode", {QByteArray::fromHex("8101043900ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090439ff")}},
		{"shutter",
		 {QByteArray::fromHex("8101044a00000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("8109044aff")}},
		{"iris",
		 {QByteArray::fromHex("8101044b00000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("8109044bff")}},
		{"gain",
		 {QByteArray::fromHex("8101044c00000000ff"), QByteArray::fromHex("8101040c00000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("8109044cff"), QByteArray::fromHex("8109040cff")}},
		{"gain_limit", {QByteArray::fromHex("8101042c00ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("8109042cff")}},
		{"expcomp_on", {QByteArray::fromHex("8101043e00ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("8109043eff")}},
		{"expcomp",
		 {QByteArray::fromHex("8101044e00000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("8109044eff")}},
		{"backlight", {QByteArray::fromHex("8101043300ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090433ff")}},
		{"drc",
		 {QByteArray::fromHex("8101042500000000ff")},
		 PIC_NIBBLES,
		 7,
		 1,
		 {QByteArray::fromHex("81090425ff")}},
		{"flicker",
		 {QByteArray::fromHex("8101042300ff")},
		 PIC_RAW,
		 4,
		 0,
		 {QByteArray::fromHex("81090455ff"), QByteArray::fromHex("81090423ff")}},
		{"wb_mode", {QByteArray::fromHex("8101043500ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090435ff")}},
		{"rgain",
		 {QByteArray::fromHex("8101044300000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("81090443ff")}},
		{"bgain",
		 {QByteArray::fromHex("8101044400000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("81090444ff")}},
		{"color_temp",
		 {QByteArray::fromHex("8101042000 00ff")},
		 PIC_NIBBLES,
		 4,
		 2,
		 {QByteArray::fromHex("81090420ff")}},
		{"saturation",
		 {QByteArray::fromHex("8101044900000000ff")},
		 PIC_NIBBLES,
		 7,
		 1,
		 {QByteArray::fromHex("81090449ff")}},
		{"hue",
		 {QByteArray::fromHex("8101044f00000000ff")},
		 PIC_NIBBLES,
		 7,
		 1,
		 {QByteArray::fromHex("8109044fff")}},
		{"luminance",
		 {QByteArray::fromHex("810104a100000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("810904a1ff")}},
		{"contrast",
		 {QByteArray::fromHex("810104a200000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("810904a2ff")}},
		{"sharp_mode", {QByteArray::fromHex("8101040500ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090405ff")}},
		{"sharpness",
		 {QByteArray::fromHex("8101044200000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("81090442ff")}},
		{"gamma", {QByteArray::fromHex("8101045b00ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("8109045bff")}},
		{"nr2d_mode", {QByteArray::fromHex("8101045000ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090450ff")}},
		{"nr2d", {QByteArray::fromHex("8101045300ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090453ff")}},
		{"nr3d", {QByteArray::fromHex("8101045400ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090454ff")}},
	};
	return specs;
}

const PicSpec *find_spec(const QString &key)
{
	for (const auto &s : pic_specs())
		if (key == s.key)
			return &s;
	return nullptr;
}

/* Inquiry replies come in several shapes: "90 50 0p", "90 50 pq",
 * "90 50 0p 0q" or "90 50 00 00 0p 0q". One payload byte is taken whole;
 * longer payloads are read as one nibble per byte. */
class visca_pic_reply : public datagram_field {
public:
	visca_pic_reply(const char *name) : datagram_field(name, 2) {}
	void encode(QByteArray &, int) override {}
	bool decode(OBSData data, QByteArray &msg) override
	{
		if (msg.size() < 4)
			return false;
		QByteArray payload = msg.mid(2, msg.size() - 3);
		int value = 0;
		if (payload.size() == 1) {
			value = (unsigned char)payload[0];
		} else {
			for (char b : payload)
				value = (value << 4) | (b & 0x0f);
		}
		obs_data_set_int(data, name, value);
		return true;
	}
};

QList<QPair<int, QString>> numbered(QStringList labels, int first = 0)
{
	QList<QPair<int, QString>> list;
	for (int i = 0; i < labels.size(); i++)
		list.append({first + i, labels[i]});
	return list;
}

} // namespace

QList<PTZPictureControl> PTZVisca::pictureControls() const
{
	QList<PTZPictureControl> &controls = pic_controls;
	if (!controls.isEmpty()) {
		/* Mark what this camera has said it can't report or set */
		QList<PTZPictureControl> list = controls;
		for (auto &ctl : list)
			if (pic_unreadable.contains(ctl.key) || pic_unsupported.contains(ctl.key))
				ctl.readable = false;
		return list;
	}

	const QString exposure = obs_module_text("PTZ.Picture.Group.Exposure");
	const QString color = obs_module_text("PTZ.Picture.Group.Color");
	const QString image = obs_module_text("PTZ.Picture.Group.Image");
	const QString noise = obs_module_text("PTZ.Picture.Group.Noise");
	auto t = [](const char *k) {
		return QString(obs_module_text(k));
	};
	const QList<QPair<int, QString>> onoff = {{0x02, t("PTZ.Picture.On")}, {0x03, t("PTZ.Picture.Off")}};

	PTZPictureControl c;

	c = {};
	c.key = "ae_mode";
	c.label = t("PTZ.Picture.ExposureMode");
	c.group = exposure;
	c.options = {{0x00, t("PTZ.Picture.Auto")},
		     {0x03, t("PTZ.Picture.Manual")},
		     {0x0a, t("PTZ.Picture.ShutterPriority")},
		     {0x0b, t("PTZ.Picture.IrisPriority")},
		     {0x0d, t("PTZ.Picture.Bright")}};
	c.roles = {{0x00, PTZPictureRole::Auto},
		   {0x03, PTZPictureRole::Manual},
		   {0x0a, PTZPictureRole::ShutterPriority},
		   {0x0b, PTZPictureRole::IrisPriority},
		   {0x0d, PTZPictureRole::Bright}};
	controls << c;

	c = {};
	c.key = "shutter";
	c.label = t("PTZ.Picture.Shutter");
	c.group = exposure;
	c.options = numbered({"1/30", "1/60", "1/90", "1/100", "1/125", "1/180", "1/250", "1/350", "1/500", "1/725",
			      "1/1000", "1/1500", "1/2000", "1/3000", "1/4000", "1/6000", "1/10000"},
			     1);
	/* Seconds per code, from the G2/V60 menu list above. Not checked on
	 * other models. Apply only confirms that the camera took the same RAW
	 * code back, not that the code means this shutter speed there: on a
	 * camera with another table the label (and the "about a stop" size of
	 * a step) can be wrong. The re-measure after each Apply still judges the
	 * real picture. The tables must be checked per model (design doc,
	 * Risks 1) */
	c.unit = PTZPictureUnit::ShutterSeconds;
	{
		const int den[] = {30,  60,   90,   100,  125,  180,  250,  350,  500,
				   725, 1000, 1500, 2000, 3000, 4000, 6000, 10000};
		for (int i = 0; i < 17; i++)
			c.numbers[i + 1] = 1.0 / den[i];
	}
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x03, 0x0a};
	controls << c;

	c = {};
	c.key = "iris";
	c.label = t("PTZ.Picture.Iris");
	c.group = exposure;
	c.options = numbered({t("PTZ.Picture.Closed"), "F11", "F9.6", "F8", "F6.8", "F5.6", "F4.8", "F4", "F3.4",
			      "F2.8", "F2.4", "F2", "F1.8"});
	c.unit = PTZPictureUnit::FNumber;
	{
		/* Code 0 (closed) has no f-number. G2/V60 menu values; the
		 * in-between stops (F9.6, F6.8, F4.8, F3.4, F2.4) are as the
		 * menu prints them and not measured */
		const double fnum[] = {11, 9.6, 8, 6.8, 5.6, 4.8, 4, 3.4, 2.8, 2.4, 2, 1.8};
		for (int i = 0; i < 12; i++)
			c.numbers[i + 1] = fnum[i];
	}
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x03, 0x0b};
	controls << c;

	c = {};
	c.key = "gain";
	c.label = t("PTZ.Picture.Gain");
	c.group = exposure;
	c.min = 0;
	c.max = 7;
	/* No dB numbers: the G2/V60 documents give the 0..7 codes but not
	 * their dB (unverified, possibly ~3-6 dB per code), so the advisor
	 * moves gain one code per suggestion and re-measures */
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x03};
	controls << c;

	c = {};
	c.key = "gain_limit";
	c.label = t("PTZ.Picture.GainLimit");
	c.group = exposure;
	c.min = 0;
	c.max = 15;
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x00, 0x0a, 0x0b, 0x0d};
	controls << c;

	c = {};
	c.key = "expcomp_on";
	c.label = t("PTZ.Picture.ExpCompOn");
	c.group = exposure;
	c.options = onoff;
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x00, 0x0a, 0x0b, 0x0d};
	controls << c;

	c = {};
	c.key = "expcomp";
	c.label = t("PTZ.Picture.ExpComp");
	c.group = exposure;
	for (int i = 0; i <= 14; i++)
		c.options.append({i, QString::asprintf("%+d", i - 7)});
	c.dependsOn = "expcomp_on";
	c.dependsValues = {0x02};
	controls << c;

	c = {};
	c.key = "backlight";
	c.label = t("PTZ.Picture.Backlight");
	c.group = exposure;
	c.options = onoff;
	controls << c;

	c = {};
	c.key = "drc";
	c.label = t("PTZ.Picture.DRC");
	c.group = exposure;
	c.min = 0;
	c.max = 8;
	controls << c;

	c = {};
	c.key = "flicker";
	c.label = t("PTZ.Picture.AntiFlicker");
	c.group = exposure;
	c.options = {{0, t("PTZ.Picture.Off")}, {1, "50 Hz"}, {2, "60 Hz"}};
	c.unit = PTZPictureUnit::Hertz;
	c.numbers = {{1, 50.0}, {2, 60.0}};
	controls << c;

	c = {};
	c.key = "wb_mode";
	c.label = t("PTZ.Picture.WBMode");
	c.group = color;
	c.options = {{0x00, t("PTZ.Picture.Auto")},    {0x01, t("PTZ.Picture.Indoor")},
		     {0x02, t("PTZ.Picture.Outdoor")}, {0x03, t("PTZ.Picture.OnePush")},
		     {0x05, t("PTZ.Picture.Manual")},  {0x20, t("PTZ.Picture.ColorTemp")}};
	c.roles = {{0x00, PTZPictureRole::Auto},    {0x01, PTZPictureRole::Indoor}, {0x02, PTZPictureRole::Outdoor},
		   {0x03, PTZPictureRole::OnePush}, {0x05, PTZPictureRole::Manual}, {0x20, PTZPictureRole::ColourTemp}};
	controls << c;

	c = {};
	c.key = "rgain";
	c.label = t("PTZ.Picture.RedGain");
	c.group = color;
	c.min = 0;
	c.max = 255;
	c.dependsOn = "wb_mode";
	c.dependsValues = {0x05};
	controls << c;

	c = {};
	c.key = "bgain";
	c.label = t("PTZ.Picture.BlueGain");
	c.group = color;
	c.min = 0;
	c.max = 255;
	c.dependsOn = "wb_mode";
	c.dependsValues = {0x05};
	controls << c;

	c = {};
	c.key = "color_temp";
	c.label = t("PTZ.Picture.ColorTemp");
	c.group = color;
	/* G2/V60: 2500..8000 K in 100 K steps (code 0x00..0x37) */
	c.unit = PTZPictureUnit::Kelvin;
	for (int i = 0; i <= 0x37; i++) {
		c.options.append({i, QString("%1 K").arg(2500 + i * 100)});
		c.numbers[i] = 2500.0 + i * 100;
	}
	c.dependsOn = "wb_mode";
	c.dependsValues = {0x20};
	controls << c;

	c = {};
	c.key = "saturation";
	c.label = t("PTZ.Picture.Saturation");
	c.group = color;
	/* G2/V60: 60..200 % in 10 % steps (menu values, unverified) */
	c.unit = PTZPictureUnit::Percent;
	for (int i = 0; i <= 14; i++) {
		c.options.append({i, QString("%1%").arg(60 + i * 10)});
		c.numbers[i] = 60.0 + i * 10;
	}
	controls << c;

	c = {};
	c.key = "hue";
	c.label = t("PTZ.Picture.Hue");
	c.group = color;
	c.min = 0;
	c.max = 14;
	controls << c;

	c = {};
	c.key = "luminance";
	c.label = t("PTZ.Picture.Brightness");
	c.group = image;
	c.min = 0;
	c.max = 14;
	controls << c;

	c = {};
	c.key = "contrast";
	c.label = t("PTZ.Picture.Contrast");
	c.group = image;
	c.min = 0;
	c.max = 14;
	controls << c;

	c = {};
	c.key = "sharp_mode";
	c.label = t("PTZ.Picture.SharpnessMode");
	c.group = image;
	c.options = {{0x02, t("PTZ.Picture.Auto")}, {0x03, t("PTZ.Picture.Manual")}};
	controls << c;

	c = {};
	c.key = "sharpness";
	c.label = t("PTZ.Picture.Sharpness");
	c.group = image;
	c.min = 0;
	c.max = 15;
	c.dependsOn = "sharp_mode";
	c.dependsValues = {0x03};
	controls << c;

	c = {};
	c.key = "gamma";
	c.label = t("PTZ.Picture.Gamma");
	c.group = image;
	c.options = {{0, t("PTZ.Picture.Default")}, {1, "0.45"}, {2, "0.50"}, {3, "0.56"}, {4, "0.63"}};
	controls << c;

	c = {};
	c.key = "nr2d_mode";
	c.label = t("PTZ.Picture.NR2DMode");
	c.group = noise;
	c.options = {{0x02, t("PTZ.Picture.Auto")}, {0x03, t("PTZ.Picture.Manual")}};
	controls << c;

	c = {};
	c.key = "nr2d";
	c.label = t("PTZ.Picture.NR2D");
	c.group = noise;
	c.options = numbered({t("PTZ.Picture.Off"), "1", "2", "3", "4", "5"});
	c.dependsOn = "nr2d_mode";
	c.dependsValues = {0x03};
	controls << c;

	c = {};
	c.key = "nr3d";
	c.label = t("PTZ.Picture.NR3D");
	c.group = noise;
	c.options = numbered({t("PTZ.Picture.Off"), "1", "2", "3", "4", "5", "6", "7", "8"});
	controls << c;

	/* The camera can't report these, so a drift check skips them */
	for (auto &ctl : controls) {
		auto spec = find_spec(ctl.key);
		ctl.readable = spec && !spec->inq.isEmpty();
	}
	return pictureControls();
}

bool PTZVisca::picSend(const QString &key, int value)
{
	auto spec = find_spec(key);
	if (!spec || pic_unsupported.contains(key))
		return false;
	int alt = pic_set_alt.value(key, 0);
	if (alt >= spec->set.size())
		return false;
	PTZCmd cmd("");
	cmd.cmd = spec->set[alt];
	if (spec->enc == PIC_RAW) {
		cmd.cmd[spec->pos] = (char)(value & 0x7f);
	} else {
		for (int i = 0; i < spec->nibbles; i++)
			cmd.cmd[spec->pos + i] = (char)((value >> (4 * (spec->nibbles - 1 - i))) & 0x0f);
	}
	pic_last_value[key] = value;
	send(cmd);
	return true;
}

bool PTZVisca::picInquire(const QString &key)
{
	auto spec = find_spec(key);
	if (!spec || pic_unreadable.contains(key) || pic_unsupported.contains(key))
		return false;
	int alt = pic_inq_alt.value(key, 0);
	if (alt >= spec->inq.size())
		return false;
	/* Field names must outlive the command; keep them for the session.
	 * The fields hold no state, so all cameras can share them */
	static QMap<QString, QByteArray> names;
	if (!names.contains(key))
		names[key] = ("pic_" + key).toUtf8();
	static QMap<QString, datagram_field *> fields;
	if (!fields.contains(key))
		fields[key] = new visca_pic_reply(names[key].constData());
	PTZInq inq("");
	inq.cmd = spec->inq[alt];
	inq.results = {fields[key]};
	pending_cmds += inq;
	send_pending();
	return true;
}

/* The value held in a picture set command */
static int pic_command_value(const PicSpec &spec, const QByteArray &cmd)
{
	if (spec.enc == PIC_RAW)
		return (unsigned char)cmd[spec.pos];
	int value = 0;
	for (int i = 0; i < spec.nibbles; i++)
		value = (value << 4) | (cmd[spec.pos + i] & 0x0f);
	return value;
}

/* The camera has reported or accepted this value. A different value still
 * pending was sent later and stays pending until it is confirmed too */
void PTZVisca::picConfirm(const QString &key, int value)
{
	QByteArray name = ("pic_" + key).toUtf8();
	auto pending = pic_pending.constFind(key);
	if (pending != pic_pending.cend() && *pending == value)
		pic_pending.remove(key);
	obs_data_set_int(settings, name.constData(), value);
	OBSDataAutoRelease changed = obs_data_create();
	obs_data_set_int(changed, name.constData(), value);
	emit settingsChanged(changed.Get());
}

void PTZVisca::picRefreshAnswered(const QString &key)
{
	if (pic_refresh_waiting.remove(key) && pic_refresh_waiting.isEmpty())
		picRefreshDone();
}

void PTZVisca::picRefreshDone()
{
	/* Anything still waiting here was not answered in time */
	QStringList unanswered(pic_refresh_waiting.cbegin(), pic_refresh_waiting.cend());
	unanswered.sort();
	if (!unanswered.isEmpty())
		ptz_info("picture refresh timed out waiting for: %s", QT_TO_UTF8(unanswered.join(", ")));
	pic_refresh_timer.stop();
	pic_refresh_waiting.clear();
	finishPictureRefresh(unanswered);
}

/* Inquiry replies have already been written to settings as pic_<key> */
void PTZVisca::picRepliesReceived(obs_data_t *replies)
{
	QList<QPair<QString, int>> values;
	for (auto item = obs_data_first(replies); item; obs_data_item_next(&item)) {
		QString name = obs_data_item_get_name(item);
		if (name.startsWith("pic_"))
			values.append({name.mid(4), (int)obs_data_item_get_int(item)});
	}
	qint64 now = QDateTime::currentMSecsSinceEpoch();
	for (const auto &kv : values) {
		const QString &key = kv.first;
		/* A reply that differs from a value sent moments ago was
		 * probably read before the camera applied it: keep that value
		 * pending until the command completes. Otherwise the camera
		 * has the final say */
		auto pending = pic_pending.constFind(key);
		if (pending != pic_pending.cend() &&
		    (*pending == kv.second || now - pic_pending_since.value(key) >= PIC_PENDING_GRACE_MS))
			pic_pending.remove(key);
		picRefreshAnswered(key);
	}
}

void PTZVisca::picCommandCompleted(const QByteArray &cmd)
{
	if (cmd.size() < 4)
		return;
	for (const auto &spec : pic_specs()) {
		for (const auto &tmpl : spec.set) {
			if (tmpl.size() != cmd.size() || tmpl.mid(1, 3) != cmd.mid(1, 3))
				continue;
			int value = pic_command_value(spec, cmd);
			QString key = spec.key;
			pic_set_strikes.remove(key);
			picConfirm(key, value);
			/* Read it back in case the camera adjusted it, and read
			 * the controls whose values depend on it (a mode) */
			picInquire(key);
			for (const auto &c : pictureControls())
				if (c.dependsOn == key)
					picInquire(c.key);
			return;
		}
	}
}

void PTZVisca::picCommandFailed(const QByteArray &cmd, int error)
{
	if (cmd.size() < 4)
		return;
	/* Only a syntax error (0x02) says the camera doesn't know a command.
	 * Buffer full (0x03), cancelled (0x04) and no socket (0x05) pass, and
	 * "not executable" (0x41) usually means the setting doesn't apply in
	 * the current mode. Taking those as "unsupported" disabled controls
	 * that work, so they only count after several in a row (0x41) or not
	 * at all. */
	bool transient = error == 0x03 || error == 0x04 || error == 0x05;
	for (const auto &spec : pic_specs()) {
		QString key = spec.key;
		for (int i = 0; i < spec.set.size(); i++) {
			if (spec.set[i].mid(1, 3) != cmd.mid(1, 3) || spec.set[i].size() != cmd.size())
				continue;
			if (transient || (error == 0x41 && ++pic_set_strikes[key] < 3)) {
				ptz_debug("camera refused the %s setting for now (error 0x%02x)", spec.key, error);
				/* Show what the camera really has. A newer value
				 * sent since stays pending */
				auto pending = pic_pending.constFind(key);
				if (pending != pic_pending.cend() && *pending == pic_command_value(spec, cmd))
					pic_pending.remove(key);
				auto v = pictureValue(key);
				if (v)
					picConfirm(key, *v);
				picInquire(key);
				return;
			}
			pic_set_strikes.remove(key);
			pic_set_alt[key] = i + 1;
			if (i + 1 < spec.set.size()) {
				ptz_info("camera rejected %s command, trying alternative", spec.key);
				picSend(key, pic_last_value.value(key));
			} else {
				ptz_info("camera does not accept the %s setting", spec.key);
				pic_unsupported += key;
				pic_pending.remove(key);
				picRefreshAnswered(key);
			}
			return;
		}
		for (int i = 0; i < spec.inq.size(); i++) {
			if (spec.inq[i].mid(1) != cmd.mid(1))
				continue;
			if (transient) {
				picRefreshAnswered(key);
				return;
			}
			pic_inq_alt[key] = i + 1;
			if (i + 1 < spec.inq.size()) {
				picInquire(key);
			} else {
				ptz_info("camera can't report its %s setting", spec.key);
				pic_unreadable += key;
				picRefreshAnswered(key);
			}
			return;
		}
	}
}

void PTZVisca::setPictureValue(const QString &key, int value)
{
	/* The value stays pending until the camera confirms it: the command
	 * completes (then it is read back), or an inquiry reports it */
	if (!picSend(key, value))
		return;
	pic_pending[key] = value;
	pic_pending_since[key] = QDateTime::currentMSecsSinceEpoch();
	/* Read it back now too, so the value is confirmed even if the
	 * command's completion never arrives (a lost UDP packet, or a camera
	 * that only acknowledges). Changing a mode can change the values the
	 * camera reports for the controls that depend on it */
	picInquire(key);
	for (const auto &c : pictureControls())
		if (c.dependsOn == key)
			picInquire(c.key);
}

void PTZVisca::refreshPicture()
{
	for (const auto &c : pictureControls())
		if (picInquire(c.key))
			pic_refresh_waiting += c.key;
	if (pic_refresh_waiting.isEmpty()) {
		picRefreshDone();
		return;
	}
	/* Restarted by each refresh, so the latest one gets its full time */
	pic_refresh_timer.start();
}
