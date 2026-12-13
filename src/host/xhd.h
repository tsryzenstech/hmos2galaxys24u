/*
 * The display.sock protocol of the OneOS fork's session ABI 1 (oneos/interface.md and
 * docs/booter.md 2.8 of OneOS), as hmos-host speaks it.
 *
 *   helper -> host   panel {"XHDP", width, height, hz, 0}       once, right after connecting
 *   host -> helper   hello {"XHD1", width, height, stride, 1}    + the frame's memfd (SCM_RIGHTS)
 *   host -> helper   flush {"XHDF", x, y, w, h}                  per changed rectangle
 *
 * Format 1 is B,G,R,X bytes. SOCK_SEQPACKET, one message per packet.
 * The same messages go between hmos-host and the HarmonyOS composer (src/display/composer/src/shm_device.cpp)
 * on <root>/dev/hmos/display.sock: there the composer is the client, gets the hello with the same memfd and
 * sends the flushes, which hmos-host passes on to the helper.
 *
 * License: Apache-2.0
 */
#ifndef HMOS_XHD_H
#define HMOS_XHD_H
#include <stdint.h>

#define XHD_MAGIC_PANEL "XHDP"
#define XHD_MAGIC_HELLO "XHD1"
#define XHD_MAGIC_FLUSH "XHDF"
/* xnuhost -> helper after the hello (an older helper ignores it): bit 1, write-only present buffers on a child of
 * the layer (OneOS runtime/display xhd::present, 2026-11-25) instead of the window's two CPU-cached ones */
#define XHD_MAGIC_OPTIONS "XHDO"
#define XHD_OPTION_PRESENT_AHB 2u
#define XHD_FORMAT_BGRX 1u
#define XHD_MAX_SIDE 16384u

struct xhd_message {
	char magic[4];
	uint32_t a, b, c, d;
};

#endif
