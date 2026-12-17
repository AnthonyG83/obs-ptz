/* Phone page - QR code and network address helpers
 *
 * SPDX-License-Identifier: GPLv2
 */
#include "phone-qr.hpp"

#include <QHostAddress>
#include <QNetworkInterface>
#include <algorithm>
#include <exception>
#include <qrcodegen.hpp>
#include <vector>

namespace phone {

QImage qrImage(const QString &text, int scale)
{
	scale = std::max(1, scale);
	try {
		const QByteArray utf8 = text.toUtf8();
		const qrcodegen::QrCode qr =
			qrcodegen::QrCode::encodeText(utf8.constData(), qrcodegen::QrCode::Ecc::MEDIUM);
		const int border = 4;
		const int n = qr.getSize();
		const int side = (n + 2 * border) * scale;
		QImage img(side, side, QImage::Format_RGB32);
		img.fill(Qt::white);
		const QRgb black = qRgb(0, 0, 0);
		for (int y = 0; y < n; y++) {
			for (int x = 0; x < n; x++) {
				if (!qr.getModule(x, y))
					continue;
				for (int dy = 0; dy < scale; dy++) {
					QRgb *line = reinterpret_cast<QRgb *>(img.scanLine((y + border) * scale + dy));
					for (int dx = 0; dx < scale; dx++)
						line[(x + border) * scale + dx] = black;
				}
			}
		}
		return img;
	} catch (const std::exception &) {
		return QImage();
	}
}

namespace {

bool is_virtual(const QNetworkInterface &iface)
{
	static const char *const names[] = {"virtual",  "vmware",    "vbox",    "hyper-v", "vethernet", "docker",
					    "wsl",      "loopback",  "tap",     "tun",     "utun",      "vpn",
					    "zerotier", "tailscale", "hamachi", "npcap",   "bridge",    "vmnet",
					    "awdl",     "llw",       "anpi",    "ipsec",   "ppp",       "teredo"};
	const QString a = iface.name().toLower();
	const QString b = iface.humanReadableName().toLower();
	for (const char *n : names)
		if (a.contains(QLatin1String(n)) || b.contains(QLatin1String(n)))
			return true;
	return iface.type() == QNetworkInterface::Virtual || iface.type() == QNetworkInterface::Ppp;
}

int private_rank(quint32 ip)
{
	if ((ip >> 16) == 0xC0A8) /* 192.168/16 */
		return 0;
	if ((ip >> 24) == 10) /* 10/8 */
		return 1;
	if ((ip >> 20) == 0xAC1) /* 172.16/12 */
		return 2;
	return 3;
}

} // namespace

QStringList lanAddresses()
{
	struct Entry {
		int rank;
		QString ip;
	};
	std::vector<Entry> entries;
	for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
		const auto flags = iface.flags();
		if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning) ||
		    (flags & QNetworkInterface::IsLoopBack))
			continue;
		const bool virt = is_virtual(iface);
		for (const QNetworkAddressEntry &e : iface.addressEntries()) {
			const QHostAddress addr = e.ip();
			if (addr.protocol() != QAbstractSocket::IPv4Protocol || addr.isLoopback() || addr.isLinkLocal())
				continue;
			const quint32 v4 = addr.toIPv4Address();
			/* Public or odd addresses only when nothing better exists;
			 * virtual adapters after every real one */
			int rank = private_rank(v4) + (virt ? 10 : 0);
			entries.push_back({rank, addr.toString()});
		}
	}
	std::stable_sort(entries.begin(), entries.end(),
			 [](const Entry &a, const Entry &b) { return a.rank < b.rank; });
	/* Virtual adapters only when there is nothing else */
	const bool have_real = !entries.empty() && entries.front().rank < 10;
	QStringList out;
	for (const Entry &e : entries)
		if (!out.contains(e.ip) && (!have_real || e.rank < 10))
			out << e.ip;
	return out;
}

} // namespace phone
