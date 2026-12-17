/* Phone page - QR code and network address helpers
 *
 * SPDX-License-Identifier: GPLv2
 */
#pragma once

#include <QImage>
#include <QString>
#include <QStringList>

namespace phone {

/* A QR code of `text` (error correction medium), `scale` pixels per
 * module, with the 4-module quiet zone. Black on white. Null on failure */
QImage qrImage(const QString &text, int scale);

/* The computer's IPv4 addresses a phone on the same Wi-Fi could use:
 * interfaces up and running, no loopback, no link-local, private ranges
 * (192.168/16, 10/8, 172.16/12) first, virtual adapters (VPN, Hyper-V,
 * VirtualBox, VMware, Docker, WSL...) only when there is nothing else */
QStringList lanAddresses();

} // namespace phone
