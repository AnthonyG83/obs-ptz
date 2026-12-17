/* Phone page - the "Use my phone" window
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See phone-dialog.hpp.
 */
#include "phone-dialog.hpp"

#include <obs-module.h>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPixmap>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include "phone-bridge.hpp"
#include "phone-qr.hpp"

namespace {

QString tr_text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QLabel *wrap_label(QWidget *parent, double scale = 1.0, bool bold = false)
{
	auto *l = new QLabel(parent);
	l->setWordWrap(true);
	l->setTextFormat(Qt::PlainText);
	if (scale != 1.0 || bold) {
		QFont f = l->font();
		if (scale != 1.0 && f.pointSizeF() > 0)
			f.setPointSizeF(f.pointSizeF() * scale);
		f.setBold(bold);
		l->setFont(f);
	}
	return l;
}

} // namespace

PhoneDialog::PhoneDialog(PhoneBridge *bridge, QWidget *parent) : QDialog(parent), m_bridge(bridge)
{
	setWindowTitle(tr_text("PTZ.Phone.Title"));
	setModal(false);
	auto *v = new QVBoxLayout(this);

	auto *scan = wrap_label(this, 1.1, true);
	scan->setText(tr_text("PTZ.Phone.Scan"));
	v->addWidget(scan);

	m_qr = new QLabel(this);
	m_qr->setAlignment(Qt::AlignCenter);
	m_qr->setMinimumSize(240, 240);
	v->addWidget(m_qr, 0, Qt::AlignHCenter);

	m_pin = wrap_label(this, 1.3, true);
	m_pin->setAlignment(Qt::AlignCenter);
	m_pin->setTextInteractionFlags(Qt::TextSelectableByMouse);
	v->addWidget(m_pin);
	m_pinHelp = wrap_label(this, 0.9);
	m_pinHelp->setText(tr_text("PTZ.Phone.PinHelp"));
	v->addWidget(m_pinHelp);

	m_count = wrap_label(this, 1.0, true);
	v->addWidget(m_count);

	m_message = wrap_label(this);
	m_message->setStyleSheet("QLabel { background: rgba(242, 201, 76, 40); border-radius: 4px; padding: 6px; }");
	m_message->hide();
	v->addWidget(m_message);

	/* Numbers only in here */
	m_detailsToggle = new QToolButton(this);
	m_detailsToggle->setText(tr_text("PTZ.Phone.Details"));
	m_detailsToggle->setCheckable(true);
	m_detailsToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	m_detailsToggle->setArrowType(Qt::RightArrow);
	m_detailsToggle->setAutoRaise(true);
	v->addWidget(m_detailsToggle);
	m_details = new QWidget(this);
	auto *dv = new QVBoxLayout(m_details);
	dv->setContentsMargins(12, 0, 0, 0);
	m_address = wrap_label(m_details);
	m_address->setTextInteractionFlags(Qt::TextSelectableByMouse);
	dv->addWidget(m_address);
	m_port = wrap_label(m_details, 0.9);
	dv->addWidget(m_port);
	auto *netRow = new QHBoxLayout();
	auto *netLabel = new QLabel(tr_text("PTZ.Phone.Network"), m_details);
	m_network = new QComboBox(m_details);
	netRow->addWidget(netLabel);
	netRow->addWidget(m_network, 1);
	dv->addLayout(netRow);
	m_details->hide();
	v->addWidget(m_details);

	auto *row = new QHBoxLayout();
	m_forget = new QPushButton(tr_text("PTZ.Phone.Forget"), this);
	m_newCode = new QPushButton(tr_text("PTZ.Phone.NewCode"), this);
	m_stop = new QPushButton(tr_text("PTZ.Phone.Stop"), this);
	auto *close = new QPushButton(tr_text("PTZ.Phone.Close"), this);
	close->setDefault(true);
	row->addWidget(m_forget);
	row->addWidget(m_newCode);
	row->addStretch(1);
	row->addWidget(m_stop);
	row->addWidget(close);
	v->addLayout(row);

	connect(m_detailsToggle, &QToolButton::toggled, this, [this](bool on) {
		m_detailsToggle->setArrowType(on ? Qt::DownArrow : Qt::RightArrow);
		m_details->setVisible(on);
		adjustSize();
	});
	connect(m_network, &QComboBox::currentIndexChanged, this, [this]() {
		if (m_bridge)
			m_bridge->setAddress(m_network->currentText());
	});
	connect(m_forget, &QPushButton::clicked, this, [this]() {
		if (m_bridge)
			m_bridge->forgetPhones();
	});
	connect(m_newCode, &QPushButton::clicked, this, [this]() {
		if (!m_bridge)
			return;
		if (!m_bridge->running())
			m_bridge->start();
		else
			m_bridge->newCode();
		refresh();
	});
	connect(m_stop, &QPushButton::clicked, this, [this]() {
		if (m_bridge)
			m_bridge->stop();
		QDialog::done(QDialog::Accepted);
	});
	connect(close, &QPushButton::clicked, this, [this]() { done(QDialog::Accepted); });
	if (bridge) {
		connect(bridge, &PhoneBridge::pairingChanged, this, &PhoneDialog::refresh);
		connect(bridge, &PhoneBridge::runningChanged, this, &PhoneDialog::refresh);
	}
	/* Tokens expire and networks change without a signal */
	auto *timer = new QTimer(this);
	timer->setInterval(2000);
	connect(timer, &QTimer::timeout, this, &PhoneDialog::refresh);
	timer->start();
	refresh();
}

void PhoneDialog::refresh()
{
	const bool on = m_bridge && m_bridge->running();
	QString message = m_bridge ? m_bridge->lastError() : QString();

	if (on) {
		/* The network may have changed (Wi-Fi joined, adapter added) */
		m_bridge->refreshAddresses();
		const QString url = m_bridge->pairUrl();
		if (url != m_shownUrl) {
			m_shownUrl = url;
			QImage img = phone::qrImage(url, 6);
			m_qr->setPixmap(QPixmap::fromImage(img));
		}
		QString pin = m_bridge->pin();
		if (pin.size() == 6)
			pin = pin.left(3) + QLatin1Char(' ') + pin.mid(3);
		m_pin->setText(QString(obs_module_text("PTZ.Phone.Pin")).arg(pin));
		const int n = m_bridge->phoneCount();
		if (n == 0)
			m_count->setText(tr_text("PTZ.Phone.NoPhone"));
		else if (n == 1)
			m_count->setText(tr_text("PTZ.Phone.OnePhone"));
		else
			m_count->setText(QString(obs_module_text("PTZ.Phone.Phones")).arg(n));
		if (m_bridge->lockedOut())
			message = tr_text("PTZ.Phone.Locked");
		else if (n >= 3)
			message = tr_text("PTZ.Phone.Full");
		else if (m_bridge->portWasBusy())
			message = tr_text("PTZ.Phone.PortBusy");

		m_address->setText(QString(obs_module_text("PTZ.Phone.Address")).arg(m_bridge->baseUrl()));
		m_port->setText(QString(obs_module_text("PTZ.Phone.PortLine")).arg(m_bridge->port()));
		const QStringList addrs = m_bridge->addresses();
		QStringList shown;
		for (int i = 0; i < m_network->count(); i++)
			shown << m_network->itemText(i);
		if (shown != addrs || m_network->currentText() != m_bridge->address()) {
			QSignalBlocker block(m_network);
			m_network->clear();
			m_network->addItems(addrs);
			m_network->setCurrentText(m_bridge->address());
		}
		m_network->setEnabled(addrs.size() > 1);
		m_forget->setEnabled(n > 0);
		m_newCode->setText(tr_text("PTZ.Phone.NewCode"));
	} else {
		m_shownUrl.clear();
		m_qr->clear();
		m_pin->clear();
		m_count->setText(tr_text("PTZ.Phone.Off"));
		m_address->clear();
		m_port->clear();
		m_forget->setEnabled(false);
		m_newCode->setText(tr_text("PTZ.Phone.TurnOn"));
	}
	m_qr->setVisible(on);
	m_pin->setVisible(on);
	m_pinHelp->setVisible(on);
	m_stop->setEnabled(on);
	m_message->setText(message);
	m_message->setVisible(!message.isEmpty());
}

void PhoneDialog::done(int result)
{
	/* Nobody connected: nothing to keep the phone page on for */
	if (m_bridge && m_bridge->running() && m_bridge->phoneCount() == 0)
		m_bridge->stop();
	QDialog::done(result);
}
