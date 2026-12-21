// SPDX-License-Identifier: BSD-2-Clause-Patent
// Binary framing protocol shared between guest XnuWiFi (XnuAWDLInterface) and host
// xnu-awdl-radio over fki byte channel 2 (/dev/xnu-chan2).
#pragma once
#include <stdint.h>

#define XNU_AWDL_CHAN        2u
#define XNU_AWDL_MAGIC       0x4c445741u /* 'AWDL' little-endian */
#define XNU_AWDL_MSG_ACTION  1u /* Raw 802.11 AWDL Action Frame (24B 802.11 hdr + 16B AWDL hdr + TLVs) */
#define XNU_AWDL_MSG_DATA    2u /* Raw 802.11 AWDL Data Frame (24B 802.11 hdr + 8B SNAP + 8B AWDL hdr + payload) */
#define XNU_AWDL_MSG_STATE   3u /* Guest -> Host 16-byte AWDL interface state snapshot */
#define XNU_AWDL_MAX_PAYLOAD 2048u

#define XNU_AWDL_FLAG_PSF     (1u << 0)
#define XNU_AWDL_FLAG_MIF     (1u << 1)
#define XNU_AWDL_FLAG_UNICAST (1u << 2)

struct XnuAwdlMsgHdr {
    uint32_t magic;
    uint8_t  type;
    uint8_t  channel;
    int8_t   rssi;
    uint8_t  flags;
    uint32_t tsUs;
    uint16_t payloadLen;
    uint16_t reserved;
} __attribute__((packed));

struct XnuAwdlStatePayload {
    uint8_t mac[6];
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t syncEnabled;
    uint8_t role;
    uint8_t reserved;
} __attribute__((packed));
