/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SODIOID_NET_CORE_H
#define SODIOID_NET_CORE_H
/*
 * The guest's network card (virtio_uml.device=<sock>:1): a private 10.0.2.0/24 whose
 * connections leave through ordinary sockets of this app, so no root is needed and the
 * phone's Wi-Fi, mobile data or VPN carries them. The phone's own loopback is closed to it.
 */
int net_start(const char *path, void (*log)(const char *msg));
#endif
