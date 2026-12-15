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

#include <qt-wrappers.hpp>
#include <obs-module.h>
#include "ptz-visca.hpp"

namespace {

enum PicEncoding { PIC_RAW, PIC_NIBBLES };

struct PicSpec {
	const char *key;
	QList<QByteArray> set; /* command templates, first is preferred */
	PicEncoding enc;
	int pos;          /* byte offset of the value in the command */
	int nibbles;      /* for PIC_NIBBLES: number of 0p bytes */
	QList<QByteArray> inq; /* empty when the camera can't report it */
};

const QList<PicSpec> &pic_specs()
{
	static const QList<PicSpec> specs = {
		{"ae_mode", {QByteArray::fromHex("8101043900ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090439ff")}},
		{"shutter", {QByteArray::fromHex("8101044a00000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("8109044aff")}},
		{"iris", {QByteArray::fromHex("8101044b00000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("8109044bff")}},
		{"gain",
		 {QByteArray::fromHex("8101044c00000000ff"), QByteArray::fromHex("8101040c00000000ff")},
		 PIC_NIBBLES,
		 6,
		 2,
		 {QByteArray::fromHex("8109044cff"), QByteArray::fromHex("8109040cff")}},
		{"gain_limit", {QByteArray::fromHex("8101042c00ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("8109042cff")}},
		{"expcomp_on", {QByteArray::fromHex("8101043e00ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("8109043eff")}},
		{"expcomp", {QByteArray::fromHex("8101044e00000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("8109044eff")}},
		{"backlight", {QByteArray::fromHex("8101043300ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090433ff")}},
		{"drc", {QByteArray::fromHex("8101042500000000ff")}, PIC_NIBBLES, 7, 1, {QByteArray::fromHex("81090425ff")}},
		{"flicker",
		 {QByteArray::fromHex("8101042300ff")},
		 PIC_RAW,
		 4,
		 0,
		 {QByteArray::fromHex("81090455ff"), QByteArray::fromHex("81090423ff")}},
		{"wb_mode", {QByteArray::fromHex("8101043500ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090435ff")}},
		{"rgain", {QByteArray::fromHex("8101044300000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("81090443ff")}},
		{"bgain", {QByteArray::fromHex("8101044400000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("81090444ff")}},
		{"color_temp", {QByteArray::fromHex("8101042000 00ff")}, PIC_NIBBLES, 4, 2,
		 {QByteArray::fromHex("81090420ff")}},
		{"saturation", {QByteArray::fromHex("8101044900000000ff")}, PIC_NIBBLES, 7, 1, {QByteArray::fromHex("81090449ff")}},
		{"hue", {QByteArray::fromHex("8101044f00000000ff")}, PIC_NIBBLES, 7, 1, {QByteArray::fromHex("8109044fff")}},
		{"luminance", {QByteArray::fromHex("810104a100000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("810904a1ff")}},
		{"contrast", {QByteArray::fromHex("810104a200000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("810904a2ff")}},
		{"sharp_mode", {QByteArray::fromHex("8101040500ff")}, PIC_RAW, 4, 0, {QByteArray::fromHex("81090405ff")}},
		{"sharpness", {QByteArray::fromHex("8101044200000000ff")}, PIC_NIBBLES, 6, 2, {QByteArray::fromHex("81090442ff")}},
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
	static QList<PTZPictureControl> controls;
	if (!controls.isEmpty())
		return controls;

	const QString exposure = obs_module_text("PTZ.Picture.Group.Exposure");
	const QString color = obs_module_text("PTZ.Picture.Group.Color");
	const QString image = obs_module_text("PTZ.Picture.Group.Image");
	const QString noise = obs_module_text("PTZ.Picture.Group.Noise");
	auto t = [](const char *k) { return QString(obs_module_text(k)); };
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
	controls << c;

	c = {};
	c.key = "shutter";
	c.label = t("PTZ.Picture.Shutter");
	c.group = exposure;
	c.options = numbered({"1/30", "1/60", "1/90", "1/100", "1/125", "1/180", "1/250", "1/350", "1/500", "1/725",
			      "1/1000", "1/1500", "1/2000", "1/3000", "1/4000", "1/6000", "1/10000"},
			     1);
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x03, 0x0a};
	controls << c;

	c = {};
	c.key = "iris";
	c.label = t("PTZ.Picture.Iris");
	c.group = exposure;
	c.options = numbered({t("PTZ.Picture.Closed"), "F11", "F9.6", "F8", "F6.8", "F5.6", "F4.8", "F4", "F3.4",
			      "F2.8", "F2.4", "F2", "F1.8"});
	c.dependsOn = "ae_mode";
	c.dependsValues = {0x03, 0x0b};
	controls << c;

	c = {};
	c.key = "gain";
	c.label = t("PTZ.Picture.Gain");
	c.group = exposure;
	c.min = 0;
	c.max = 7;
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
	controls << c;

	c = {};
	c.key = "wb_mode";
	c.label = t("PTZ.Picture.WBMode");
	c.group = color;
	c.options = {{0x00, t("PTZ.Picture.Auto")},
		     {0x01, t("PTZ.Picture.Indoor")},
		     {0x02, t("PTZ.Picture.Outdoor")},
		     {0x03, t("PTZ.Picture.OnePush")},
		     {0x05, t("PTZ.Picture.Manual")},
		     {0x20, t("PTZ.Picture.ColorTemp")}};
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
	for (int i = 0; i <= 0x37; i++)
		c.options.append({i, QString("%1 K").arg(2500 + i * 100)});
	c.dependsOn = "wb_mode";
	c.dependsValues = {0x20};
	controls << c;

	c = {};
	c.key = "saturation";
	c.label = t("PTZ.Picture.Saturation");
	c.group = color;
	for (int i = 0; i <= 14; i++)
		c.options.append({i, QString("%1%").arg(60 + i * 10)});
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
	return controls;
}

void PTZVisca::picSend(const QString &key, int value)
{
	auto spec = find_spec(key);
	if (!spec || pic_unsupported.contains(key))
		return;
	int alt = pic_set_alt.value(key, 0);
	if (alt >= spec->set.size())
		return;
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
}

void PTZVisca::picInquire(const QString &key)
{
	auto spec = find_spec(key);
	if (!spec || pic_unreadable.contains(key) || pic_unsupported.contains(key))
		return;
	int alt = pic_inq_alt.value(key, 0);
	if (alt >= spec->inq.size())
		return;
	/* Field names must outlive the command; keep them for the session */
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
}

void PTZVisca::picCommandFailed(const QByteArray &cmd)
{
	if (cmd.size() < 4)
		return;
	for (const auto &spec : pic_specs()) {
		QString key = spec.key;
		for (int i = 0; i < spec.set.size(); i++) {
			if (spec.set[i].mid(1, 3) != cmd.mid(1, 3) || spec.set[i].size() != cmd.size())
				continue;
			pic_set_alt[key] = i + 1;
			if (i + 1 < spec.set.size()) {
				ptz_info("camera rejected %s command, trying alternative", spec.key);
				picSend(key, pic_last_value.value(key));
			} else {
				ptz_info("camera does not accept the %s setting", spec.key);
				pic_unsupported += key;
			}
			return;
		}
		for (int i = 0; i < spec.inq.size(); i++) {
			if (spec.inq[i].mid(1) != cmd.mid(1))
				continue;
			pic_inq_alt[key] = i + 1;
			if (i + 1 < spec.inq.size()) {
				picInquire(key);
			} else {
				ptz_info("camera can't report its %s setting", spec.key);
				pic_unreadable += key;
			}
			return;
		}
	}
}

void PTZVisca::setPictureValue(const QString &key, int value)
{
	picSend(key, value);
	/* Show the new value straight away. Settings that can be read back
	 * are confirmed by an inquiry once the command has gone */
	QByteArray name = ("pic_" + key).toUtf8();
	obs_data_set_int(settings, name.constData(), value);
	OBSDataAutoRelease changed = obs_data_create();
	obs_data_set_int(changed, name.constData(), value);
	emit settingsChanged(changed.Get());
	picInquire(key);
	/* Changing a mode can change the values the camera reports for the
	 * controls that depend on it */
	for (const auto &c : pictureControls())
		if (c.dependsOn == key)
			picInquire(c.key);
}

void PTZVisca::refreshPicture()
{
	for (const auto &c : pictureControls())
		picInquire(c.key);
}
