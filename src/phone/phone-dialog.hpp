/* Phone page - the "Use my phone" window
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Opened by the Camera colour dock's "Use my phone" button. Not modal.
 * Shows the QR code (rendered with qrcodegen), the 6-digit number to type,
 * how many phones are connected, "Forget phones" and "Stop". Numbers like
 * the address and port appear only under Details, with a network choice
 * when the computer has several. Closing the window leaves the phone page
 * on while a phone is connected, and turns it off otherwise; "Stop" always
 * turns it off.
 */
#pragma once

#include <QDialog>
#include <QPointer>

class PhoneBridge;
class QLabel;
class QComboBox;
class QPushButton;
class QToolButton;
class QWidget;

class PhoneDialog : public QDialog {
	Q_OBJECT

public:
	PhoneDialog(PhoneBridge *bridge, QWidget *parent);

public slots:
	void refresh();

protected:
	void done(int result) override;

private:
	QPointer<PhoneBridge> m_bridge;
	QLabel *m_qr = nullptr;
	QLabel *m_pin = nullptr;
	QLabel *m_pinHelp = nullptr;
	QLabel *m_count = nullptr;
	QLabel *m_message = nullptr;
	QToolButton *m_detailsToggle = nullptr;
	QWidget *m_details = nullptr;
	QLabel *m_address = nullptr;
	QLabel *m_port = nullptr;
	QComboBox *m_network = nullptr;
	QPushButton *m_forget = nullptr;
	QPushButton *m_newCode = nullptr;
	QPushButton *m_stop = nullptr;
	QString m_shownUrl;
};
