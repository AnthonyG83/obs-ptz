/* Pan Tilt Zoom camera instance
 *
 * Copyright 2020 Grant Likely <grant.likely@secretlab.ca>
 *
 * SPDX-License-Identifier: GPLv2
 */
#pragma once

#include <optional>
#include <QObject>
#include <QTimer>
#include "protocol-helpers.hpp"
#include "ptz-device.hpp"

#define VISCA_RESPONSE_ADDRESS 0x30
#define VISCA_RESPONSE_ACK 0x40
#define VISCA_RESPONSE_COMPLETED 0x50
#define VISCA_RESPONSE_ERROR 0x60
#define VISCA_PACKET_SENDER(pkt) ((unsigned)((pkt)[0] & 0x70) >> 4)

extern const PTZCmd VISCA_ENUMERATE;

/*
 * VISCA Abstract base class, used for both Serial UART and UDP implementations
 */
class PTZVisca : public PTZDevice {
	Q_OBJECT

public:
	static const QMap<int, std::string> viscaVendors;
	static const QMap<int, std::string> viscaModels;
	static const QMap<QString, PTZInq> inquires;

protected:
	unsigned int timeout_retry = 0;
	unsigned int missed_replies = 0;
	unsigned int address;
	bool protocol_trace = false;
	QMap<QByteArray, QByteArray> replyLast;
	QMap<QByteArray, int> replyCount;
	QList<PTZCmd> pending_cmds;
	std::optional<PTZCmd> active_cmd[8];
	QTimer timeout_timer;
	QTimer update_timer;

	unsigned int visca_pan_speed_max = 0x18;
	unsigned int visca_tilt_speed_max = 0x14;
	unsigned int visca_zoom_speed_max = 7;
	unsigned int visca_focus_speed_max = 7;

	bool send_pantilt();
	virtual void send_immediate(const QByteArray &msg) = 0;
	/* Replies carry the sequence number of the packet they answer, so a
	 * reply to an earlier copy of a packet is recognised and dropped */
	virtual bool repliesHaveSequence() const { return false; }
	/* Packets are never lost while connected, so none is sent twice */
	virtual bool isReliableLink() const { return false; }
	void send_packet(const QByteArray &msg);
	void send(PTZCmd cmd);
	void send(PTZCmd cmd, QList<int> args);
	void send_pending();
	void timeout();
	void update_timer_callback();
	void scan_commands();
	void write_replies_to_log();

	/* Picture settings (ptz-visca-picture.cpp). Several cameras answer
	 * some of these on different opcodes, so each control has a list of
	 * alternatives and moves to the next one when the camera rejects it */
	QMap<QString, int> pic_set_alt;
	QMap<QString, int> pic_inq_alt;
	QMap<QString, int> pic_last_value;
	QMap<QString, int> pic_set_strikes;
	/* When each pending picture value was sent (ms since the epoch) */
	QMap<QString, qint64> pic_pending_since;
	QSet<QString> pic_unreadable;
	QSet<QString> pic_unsupported;
	/* Built once per camera, so one camera's quirks don't leak into another */
	mutable QList<PTZPictureControl> pic_controls;
	/* Inquiries of the running picture refresh still waiting for a reply */
	QSet<QString> pic_refresh_waiting;
	QTimer pic_refresh_timer;
	bool picSend(const QString &key, int value);
	bool picInquire(const QString &key);
	void picConfirm(const QString &key, int value);
	void picRefreshAnswered(const QString &key);
	void picRefreshDone();
	void picRepliesReceived(obs_data_t *replies);
	void picCommandCompleted(const QByteArray &cmd);
	void picCommandFailed(const QByteArray &cmd, int error);

protected slots:
	void receive(const QByteArray &msg);
	void get(calldata_t *cd) const override;
	void set(calldata_t *cd) override;

public:
	PTZVisca(OBSData config);
	obs_properties_t *get_obs_properties() override;

	void getDefaults(OBSData config) const override;
	void update(OBSData config) override;
	void save(OBSData config) const override;

	void cmd_get_camera_info();

	void do_update() override;
	void pantilt_rel(double pan, double tilt) override;
	void pantilt_abs(double pan, double tilt) override;
	void pantilt_home() override;
	void zoom_abs(double pos) override;
	void set_autofocus(bool enabled) override;
	void focus_onetouch() override;
	void memory_reset(int i) override;
	void memory_set(int i) override;
	void memory_recall(int i) override;

	QList<PTZPictureControl> pictureControls() const override;
	void setPictureValue(const QString &key, int value) override;
	void refreshPicture() override;
	/* Phase 3: VISCA confirms picture values (completion + read-back) */
	bool supportsPictureApply() const override { return true; }
	bool triggerWhiteBalanceOnePush() override;
	QVariantMap currentPosition() const override;
	void restorePosition(const QVariantMap &pos) override;
	void requestPositionUpdate() override;
	/* Automatic framing: absolute pan/tilt (+ zoom direct), no focus */
	bool supportsFramingMoves() const override { return true; }
	bool framingMoveTo(int pan, int tilt, std::optional<int> zoom) override;
	void framingStop() override;
};
