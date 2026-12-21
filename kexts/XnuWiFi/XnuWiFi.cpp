// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuWiFi: Native Skywalk IO80211Controller + IO80211InfraProtocol (en1) + IO80211AWDLProtocol (awdl0)
// for xnulinux on macOS 27.3 (26C62) arm64e.
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/network/IONetworkMedium.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSByteOrder.h>
#include <linux64/linux64_abi.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "IO80211ABI.h"
#include "XnuAwdlProto.h"

extern "C" {
typedef void (*linux64_chan_handler_t)(void* arg);
int linux64_chan_open(unsigned int chan, linux64_chan_handler_t handler, void* arg);
void linux64_chan_close(unsigned int chan);
long linux64_chan_read(unsigned int chan, void* buffer, unsigned long size);
long linux64_chan_write(unsigned int chan, const void* bytes, unsigned long length);
unsigned int linux64_chan_state(unsigned int chan, unsigned long* in, unsigned long* out);
}

namespace {

constexpr size_t kCCPipeOptionsSize = 0x350;
constexpr size_t kCCStreamOptionsSize = 0x358;
constexpr const char* kOwnerId = "org.xnulinux.driver.XnuWiFi";

constexpr IOReturn kProhibited = (IOReturn)0x3a;

// Skywalk pool/queue sizing
constexpr uint32_t kInfraTxQueues = 2;
constexpr uint32_t kInfraTxCap = 0x100;
constexpr uint32_t kInfraRxCap = 0x200;
constexpr uint32_t kInfraPoolPkts = 0x400;
constexpr uint32_t kPoolBufSize = 0x800;

// AWDL requires a generous TX pool (2048 packets) so QUIC/AirDrop uploads never stall
constexpr uint32_t kAwdlTxCap = 0x400;
constexpr uint32_t kAwdlRxCap = 0x400;
constexpr uint32_t kAwdlPoolPkts = 0x800;

// AWDL timeline constants (16 TU per AW, 4 AWs = 64 TU = 65536 us per EAW)
constexpr uint32_t kAwdlTuUs = 1024;
constexpr uint32_t kAwdlAwUs = 16 * kAwdlTuUs;
constexpr uint32_t kAwdlAwPerEaw = 4;
constexpr uint32_t kAwdlMsgAwStart = 0x29;
constexpr uint32_t kAwdlMsgAwEnd = 0x2b;
constexpr uint32_t kAwdlBpfTypeActionFrame = 0xc;
constexpr uint32_t kAwdlRxPoolCount = 16;
constexpr uint32_t kAwdlRxBufCap = 2048;

static IO80211DynamicBufferPool* gAwdlRxPool = nullptr;

struct AwdlActFrmHdr {
    uint8_t  sa[6];
    uint8_t  rsvd0[6];
    uint32_t chVersion;
    uint32_t channel;
    uint32_t chFlags;
    uint8_t  rsvd1[0x10];
    uint32_t rate;
    int32_t  rssi;
    uint32_t rxTime;
    uint8_t  rsvd2[0x14];
};
static_assert(sizeof(AwdlActFrmHdr) == 0x48, "AwdlActFrmHdr must be 0x48 bytes");
static_assert(sizeof(XnuAwdlMsgHdr) == 16, "XnuAwdlMsgHdr must be 16 bytes");
static_assert(sizeof(XnuAwdlStatePayload) == 16, "XnuAwdlStatePayload must be 16 bytes");

// Supported channels (2.4 GHz + 5 GHz UNII-1 & UNII-3 including AWDL social channels 6, 44, 149)
constexpr uint8_t kChannels[] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    36, 40, 44, 48,
    149, 153, 157, 161, 165
};

constexpr uint8_t kDefaultAwdlMac[6] = { 0x02, 0x58, 0x4e, 0x55, 0x00, 0x03 };
constexpr uint8_t kAwdlBssidDef[6]   = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
constexpr uint32_t kDefaultChannel   = 149;

template <typename T>
inline void put(void* base, size_t off, T v) {
    memcpy((uint8_t*)base + off, &v, sizeof(v));
}

template <typename T>
inline T get(const void* base, size_t off) {
    T v{};
    memcpy(&v, (const uint8_t*)base + off, sizeof(v));
    return v;
}

inline void safeRel(OSObject* o) {
    if (o) o->release();
}

inline uint64_t nowUs() {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000;
}

inline uint32_t chanFlags(uint32_t ch) {
    return (ch > 14 ? 0x10u : 0x8u) | 0x2u; // 5GHz/2.4GHz | 20MHz
}

struct AwdlAwStart {
    uint32_t seq;
    uint32_t role;
    uint8_t  master[6];
    uint8_t  topMaster[6];
    uint32_t startUsBe;
    uint32_t chVersion;
    uint32_t channel;
    uint32_t chFlags;
};
static_assert(sizeof(AwdlAwStart) == 0x24, "apple80211_availability_window_start size");

struct AwdlAwEnd {
    uint32_t channel;
    uint32_t timeUs;
    uint32_t b8;
    uint32_t wc;
    uint8_t  stats[0x18];
};
static_assert(sizeof(AwdlAwEnd) == 0x28, "apple80211_availability_window_end size");

struct VirtIfCreateData {
    uint32_t version;
    uint8_t  mac[6];
    uint16_t unk1;
    uint32_t role;
    uint8_t  bsd_name[15];
} __attribute__((packed));

struct VersionLayout {
    uint32_t version;
    uint16_t stringLen;
    char     string[256];
};

static bool parseMacBootArg(const char* key, uint8_t out[6]) {
    char buf[32];
    bzero(buf, sizeof(buf));
    if (!PE_parse_boot_argn(key, buf, sizeof(buf) - 1)) return false;
    uint8_t m[6] = {};
    const char* p = buf;
    for (int i = 0; i < 6; i++) {
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = hex(p[0]), lo = hex(p[1]);
        if (hi < 0 || lo < 0) return false;
        m[i] = (uint8_t)((hi << 4) | lo);
        p += 2;
        if (i < 5) {
            if (*p != ':' && *p != '-') return false;
            p++;
        }
    }
    memcpy(out, m, 6);
    return true;
}

static IOReturn fillVersion(apple80211_version_data* data, const char* text) {
    if (!data) return kIOReturnBadArgument;
    auto* d = (VersionLayout*)data;
    d->version = 1;
    size_t n = strlen(text);
    if (n > sizeof(d->string) - 1) n = sizeof(d->string) - 1;
    memcpy(d->string, text, n);
    d->string[n] = '\0';
    d->stringLen = (uint16_t)n;
    return kIOReturnSuccess;
}

static IOReturn fillSupportedChannels(void* d) {
    if (!d) return kIOReturnBadArgument;
    const uint32_t n = (uint32_t)sizeof(kChannels);
    put<uint32_t>(d, 0, 1);
    put<uint32_t>(d, 4, n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ch = kChannels[i];
        put<uint32_t>(d, 8 + 12 * i, 1);
        put<uint32_t>(d, 8 + 12 * i + 4, ch);
        put<uint32_t>(d, 8 + 12 * i + 8, (ch > 14 ? 0x10u : 0x8u) | 0x2u | 0x80u);
    }
    return kIOReturnSuccess;
}

} // namespace

// Forward declarations
class XnuWiFi;
class XnuWiFiInfra;

// ============================================================================
// XnuAWDLInterface : IO80211AWDLProtocol  (awdl0)
// ============================================================================
class XnuAWDLInterface : public IO80211AWDLProtocol {
    OSDeclareDefaultStructors(XnuAWDLInterface)
public:
    const char* getBSDNamePrefix() override { return "awdl"; }
    IOReturn enable(uint32_t options) override;
    IOReturn disable(uint32_t options) override;
    void free() override;

    IOReturn registerAwdlInterface(const uint8_t mac[6]);
    void setAwdlCurrentChannelSequenceIndex(uint32_t idx) override { fSeqIndex = idx; }

    // Pure virtual overrides we actively handle (define guards before including stubs)
    #define XNU_HAVE_setMacAddress
    IOReturn setMacAddress(ether_addr& addr) override {
        uint8_t forced[6];
        if (parseMacBootArg("xnu_awdl_mac", forced)) {
            memcpy(fSelfMac, forced, 6);
            memcpy(&addr, forced, 6);
        } else {
            memcpy(fSelfMac, &addr, 6);
        }
        sendStateSync();
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_SYNC_ENABLED
    IOReturn getAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 0);
        put<uint32_t>(d, 8, fSyncEnabled);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_SYNC_ENABLED
    IOReturn setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled* d) override;

    #define XNU_HAVE_getAWDL_SYNC_PARAMS
    IOReturn getAWDL_SYNC_PARAMS(apple80211_awdl_sync_params* d) override {
        if (!d || !fSyncParamsSet) return kIOReturnUnsupported;
        memcpy(d, fSyncParamsRaw, sizeof(fSyncParamsRaw));
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_SYNC_PARAMS
    IOReturn setAWDL_SYNC_PARAMS(apple80211_awdl_sync_params* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fSyncParamsRaw, d, sizeof(fSyncParamsRaw));
        fSyncParamsSet = true;
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE
    IOReturn getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence* d) override {
        if (!d || !fSeqSet) return kIOReturnUnsupported;
        memcpy(d, fRawSeq, sizeof(fRawSeq));
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE
    IOReturn setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fRawSeq, d, sizeof(fRawSeq));
        fSeqSet = true;
        // apple80211_awdl_sync_channel_sequence: count at +5, 16x 12-byte apple80211_channel starting at +0xc (ch at +4)
        uint8_t n = fRawSeq[5];
        if (n > 16) n = 16;
        if (n > 0) {
            for (uint32_t i = 0; i < 16; i++) {
                uint8_t ch = fRawSeq[0xc + 12 * (i % n) + 4];
                if (ch > 196) ch = 0;
                fSlotCh[i] = ch;
            }
        }
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_MASTER_CHANNEL
    IOReturn getAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel* d) override {
        if (!d || !fMasterChSet) return kIOReturnUnsupported;
        memcpy(d, fRawMasterCh, sizeof(fRawMasterCh));
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_MASTER_CHANNEL
    IOReturn setAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fRawMasterCh, d, sizeof(fRawMasterCh));
        fMasterChSet = true;
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_SYNC_STATE
    IOReturn getAWDL_SYNC_STATE(apple80211_awdl_sync_state* d) override {
        if (!d || !fSyncStateSet) return kIOReturnUnsupported;
        memcpy(d, fRawSyncState, sizeof(fRawSyncState));
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_SYNC_STATE
    IOReturn setAWDL_SYNC_STATE(apple80211_awdl_sync_state* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fRawSyncState, d, sizeof(fRawSyncState));
        fSyncStateSet = true;
        fRole = get<uint32_t>(d, 4);
        memcpy(fMasterAddr, (const uint8_t*)d + 8, 6);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_ELECTION_PARAMS
    IOReturn getAWDL_ELECTION_PARAMS(apple80211_awdl_election_params* d) override {
        if (!d || !fElectionSet) return kIOReturnUnsupported;
        memcpy(d, fElectionRaw, sizeof(fElectionRaw));
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_ELECTION_PARAMS
    IOReturn setAWDL_ELECTION_PARAMS(apple80211_awdl_election_params* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fElectionRaw, d, sizeof(fElectionRaw));
        fElectionSet = true;
        memcpy(fTopMaster, (const uint8_t*)d + 0x16, 6);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_ELECTION_METRIC
    IOReturn getAWDL_ELECTION_METRIC(apple80211_awdl_election_metric* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, fElectionMetric);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_ELECTION_METRIC
    IOReturn setAWDL_ELECTION_METRIC(apple80211_awdl_election_metric* d) override {
        if (!d) return kIOReturnBadArgument;
        fElectionMetric = get<uint32_t>(d, 4);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_ELECTION_ID
    IOReturn getAWDL_ELECTION_ID(apple80211_awdl_election_id* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, fElectionId);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_ELECTION_ID
    IOReturn setAWDL_ELECTION_ID(apple80211_awdl_election_id* d) override {
        if (!d) return kIOReturnBadArgument;
        fElectionId = get<uint32_t>(d, 4);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getAWDL_PRESENCE_MODE
    IOReturn getAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, fPresenceMode);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_PRESENCE_MODE
    IOReturn setAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode* d) override {
        if (!d) return kIOReturnBadArgument;
        fPresenceMode = get<uint32_t>(d, 4);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_BSSID
    IOReturn setAWDL_BSSID(apple80211_awdl_bssid* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fBssid, (const uint8_t*)d + 4, 6);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getBSSID
    IOReturn getBSSID(apple80211_bssid_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        memcpy((uint8_t*)d + 4, fBssid, 6);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_SYNC_FRAME_TEMPLATE
    IOReturn setAWDL_SYNC_FRAME_TEMPLATE(apple80211_awdl_sync_frame_template* d) override {
        if (!d) return kIOReturnBadArgument;
        uint32_t len = get<uint32_t>(d, 4);
        if (len > 0 && len <= sizeof(fPsfTlv)) {
            memcpy(fPsfTlv, (const uint8_t*)d + 8, len);
            fPsfTlvLen = len;
            fPsfTemplateUpdates++;
            if (fPsfTemplateUpdates <= 3)
                IOLog("XnuWiFi[awdl0]: PSF template updated (%u bytes)\n", len);
        }
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setAWDL_OOB_AUTO_REQUEST
    IOReturn setAWDL_OOB_AUTO_REQUEST(apple80211_awdl_oob_request* d) override {
        return handleOobRequest((const uint8_t*)d, true);
    }

    #define XNU_HAVE_setAWDL_OOB_REQUEST
    IOReturn setAWDL_OOB_REQUEST(apple80211_awdl_oob_request* d) override {
        return handleOobRequest((const uint8_t*)d, false);
    }

    #define XNU_HAVE_getPEER_CACHE_MAXIMUM_SIZE
    IOReturn getPEER_CACHE_MAXIMUM_SIZE(apple80211_peer_cache_maximum_size* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 64);
        return kIOReturnSuccess;
    }

    // Configure-handshake setters that Apple's IO80211AWDLPeerManager::configure requires to succeed
    #define XNU_HAVE_setSSID
    IOReturn setSSID(apple80211_ssid_data*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setCHANNEL
    IOReturn setCHANNEL(apple80211_channel_data*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS
    IOReturn setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(apple80211_awdl_extension_state_machine_parameter*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_ELECTION_RSSI_THRESHOLDS
    IOReturn setAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setPEER_CACHE_CONTROL
    IOReturn setPEER_CACHE_CONTROL(apple80211_peer_cache_control*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_PEER_TRAFFIC_REGISTRATION
    IOReturn setAWDL_PEER_TRAFFIC_REGISTRATION(apple80211_awdl_peer_traffic_registration*) override {
        fTrafficRegCount++;
        return kIOReturnSuccess;
    }
    #define XNU_HAVE_setAWDL_SECONDARY_MASTER_CHANNEL
    IOReturn setAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_AF_TX_MODE
    IOReturn setAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_MIN_RATE
    IOReturn setAWDL_MIN_RATE(apple80211_awdl_min_rate*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_ENCRYPTION_KEYS
    IOReturn setAWDL_ENCRYPTION_KEYS(apple80211_key*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_ENCRYPTION_TYPE
    IOReturn setAWDL_ENCRYPTION_TYPE(apple80211_encrypt*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_TXCAL_PERIOD
    IOReturn setAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_AWDL_ADVERTISERS
    IOReturn setAWDL_AWDL_ADVERTISERS(awdl_peer_advert_add*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_DFSP_CONFIG
    IOReturn setAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_DFSP_UCSA_CONFIG
    IOReturn setAWDL_DFSP_UCSA_CONFIG(apple80211_awdl_dfsp_ucsa_config*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setTX_RATE
    IOReturn setTX_RATE(apple80211_tx_rate*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setP2P_COEX_PROTECTION
    IOReturn setP2P_COEX_PROTECTION(apple80211_p2p_coex_protection*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setPSF_DWELL
    IOReturn setPSF_DWELL(apple80211_awdl_psf_dwell_params*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_CONFIG
    IOReturn setAWDL_CONFIG(apple80211_awdl_config_request*) override { return kIOReturnSuccess; }
    #define XNU_HAVE_setAWDL_RTG_PEER_STATS_CONFIG
    IOReturn setAWDL_RTG_PEER_STATS_CONFIG(apple80211_rtg_peer_stats_cfg*) override { return kIOReturnSuccess; }

    #include "XnuAWDLStubs.inc"

private:
    static uint32_t txSubAction(OSObject* owner, IOSkywalkTxSubmissionQueue*, IOSkywalkPacket* const* pkts, uint32_t count, void*);
    static uint32_t txCompAction(OSObject*, IOSkywalkTxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*) { return 0; }
    static uint32_t rxCompAction(OSObject*, IOSkywalkRxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*) { return 0; }
    static void tlTimerFired(OSObject* owner, IOTimerEventSource* sender);
    static void dpTimerFired(OSObject* owner, IOTimerEventSource* sender);
    static void awdlChanEvent(void* arg);
    static void reopenChanCall(thread_call_param_t p0, thread_call_param_t);

    void onTimelineTick();
    void onDatapathTick();
    void drainRxQueue();
    uint32_t submitDataPackets(IOSkywalkPacket* const* pkts, uint32_t count);
    IOReturn handleOobRequest(const uint8_t* req, bool isAuto);
    void sendStateSync();
    bool sendHostMsg(uint8_t type, uint8_t ch, int8_t rssi, uint8_t flags, const void* payload, uint16_t len);
    void buildAndSendActionFrame(uint8_t subtype, const uint8_t da[6], const uint8_t* tlvs, uint32_t tlvLen, uint8_t ch);
    void deliverRxActionFrame(const uint8_t* frame, uint32_t len, uint8_t ch, int8_t rssi, uint32_t tsUs);
    void deliverRxDataFrame(const uint8_t* frame, uint32_t len);
    void touchUnicastLinkActivity(bool isTx);
    void destroyQueues();

    struct RxSlot {
        XnuAwdlMsgHdr hdr;
        uint8_t       data[XNU_AWDL_MAX_PAYLOAD];
    };
    static constexpr uint32_t kRxQueueSlots = 32;

    IOSkywalkPacketBufferPool* fPool = nullptr;
    IOSkywalkTxSubmissionQueue* fTxSub = nullptr;
    IOSkywalkTxCompletionQueue* fTxComp = nullptr;
    IOSkywalkRxCompletionQueue* fRxComp = nullptr;
    IO80211WorkQueue* fQueuedLoop = nullptr;
    IOTimerEventSource* fTlTimer = nullptr;
    IOTimerEventSource* fDpTimer = nullptr;
    IOLock* fChanTxLock = nullptr;
    IOLock* fChanRxLock = nullptr;
    thread_call_t fReopenCall = nullptr;
    uint32_t fChanNum = XNU_AWDL_CHAN;
    bool fChanOpen = false;
    bool fHostWasOpen = false;
    volatile bool fStopping = false;
    bool fDpEnabled = false;

    // Deferred Skywalk TX completion ring (never complete inside txSubAction)
    IOSkywalkPacket* fTxPending[64] = {};
    uint32_t fTxPendingN = 0;
    uint16_t fDataSeq = 0;
    uint16_t fMgmtSeq = 0;

    // Heap-allocated framing & RX ring buffers (keep class < 16 KB)
    static constexpr uint32_t kRxStreamCap = 8192;
    uint8_t* fRxStream = nullptr;
    uint32_t fRxStreamLen = 0;
    RxSlot*  fRxQueue = nullptr;
    uint32_t fRxQHead = 0;
    uint32_t fRxQTail = 0;
    RxSlot*  fRxScratch = nullptr;
    uint8_t* fTxFrameBuf = nullptr;
    uint8_t* fTxMsgBuf = nullptr;

    // MIF / OOB action frame payload from IO80211AWDLPeerManager
    uint8_t  fMifTlv[1400] = {};
    uint32_t fMifTlvLen = 0;
    uint8_t  fMifDa[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    uint8_t  fSelfMac[6] = {};
    uint8_t  fBssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
    uint8_t  fMasterAddr[6] = {};
    uint8_t  fTopMaster[6] = {};
    uint32_t fSyncEnabled = 0;
    uint32_t fRole = 1;
    uint32_t fPresenceMode = 4;
    uint32_t fElectionId = 0;
    uint32_t fElectionMetric = 60;
    uint32_t fSeqIndex = 0;
    uint16_t fAwSeq = 0;
    bool     fEndPending = false;
    uint8_t  fEndCh = 149;
    uint64_t fEndUs = 0;

    uint8_t  fSlotCh[16] = { 149, 149, 149, 149, 149, 149, 6, 149, 149, 149, 149, 149, 149, 149, 149, 149 };
    uint8_t  fSyncParamsRaw[0x18] = {};
    bool     fSyncParamsSet = false;
    uint8_t  fRawSeq[0xd0] = {};
    bool     fSeqSet = false;
    uint8_t  fRawMasterCh[16] = {};
    bool     fMasterChSet = false;
    uint8_t  fRawSyncState[16] = {};
    bool     fSyncStateSet = false;
    uint8_t  fElectionRaw[0x24] = {};
    bool     fElectionSet = false;

    uint8_t  fPsfTlv[1400] = {};
    uint32_t fPsfTlvLen = 0;
    uint32_t fPsfTemplateUpdates = 0;
    uint32_t fOobUpdates = 0;
    uint32_t fTrafficRegCount = 0;
    uint32_t fAwTicks = 0;
    uint32_t fRxAfCount = 0;
    uint32_t fRxDataCount = 0;
    uint32_t fTxAfCount = 0;
    uint32_t fTxDataCount = 0;
};
OSDefineMetaClassAndStructors(XnuAWDLInterface, IO80211AWDLProtocol)

uint32_t XnuAWDLInterface::txSubAction(OSObject* owner, IOSkywalkTxSubmissionQueue*, IOSkywalkPacket* const* pkts, uint32_t count, void*) {
    auto* self = (XnuAWDLInterface*)owner;
    return self ? self->submitDataPackets(pkts, count) : 0;
}

void XnuAWDLInterface::touchUnicastLinkActivity(bool isTx) {
    IO80211PeerManager* pm = getPeerManager();
    if (!pm) return;
    uint64_t now = mach_absolute_time();
    if (isTx) pm->setLastUnicastTxLinkActivity(now);
    else pm->setLastUnicastRxLinkActivity(now);
}

bool XnuAWDLInterface::sendHostMsg(uint8_t type, uint8_t ch, int8_t rssi, uint8_t flags, const void* payload, uint16_t len) {
    if (!fChanOpen || !fChanTxLock || !fTxMsgBuf || fStopping || len > XNU_AWDL_MAX_PAYLOAD) return false;
    IOLockLock(fChanTxLock);
    unsigned long in = 0, out = 0;
    unsigned int st = linux64_chan_state(fChanNum, &in, &out);
    uint32_t total = (uint32_t)sizeof(XnuAwdlMsgHdr) + len;
    bool ok = false;
    if ((st & LINUX64_CHAN_OPEN) && !(st & LINUX64_CHAN_HUP) && out >= total) {
        XnuAwdlMsgHdr hdr{};
        hdr.magic = XNU_AWDL_MAGIC;
        hdr.type = type;
        hdr.channel = ch;
        hdr.rssi = rssi;
        hdr.flags = flags;
        hdr.tsUs = (uint32_t)nowUs();
        hdr.payloadLen = len;
        hdr.reserved = 0;
        memcpy(fTxMsgBuf, &hdr, sizeof(hdr));
        if (len > 0 && payload) memcpy(fTxMsgBuf + sizeof(hdr), payload, len);
        long w = linux64_chan_write(fChanNum, fTxMsgBuf, total);
        ok = (w == (long)total);
    }
    IOLockUnlock(fChanTxLock);
    return ok;
}

void XnuAWDLInterface::sendStateSync() {
    XnuAwdlStatePayload st{};
    memcpy(st.mac, fSelfMac, 6);
    memcpy(st.bssid, fBssid, 6);
    st.channel = fEndCh ? fEndCh : (uint8_t)kDefaultChannel;
    st.syncEnabled = (uint8_t)(fSyncEnabled ? 1 : 0);
    st.role = (uint8_t)fRole;
    sendHostMsg(XNU_AWDL_MSG_STATE, st.channel, 0, 0, &st, sizeof(st));
}

void XnuAWDLInterface::buildAndSendActionFrame(uint8_t subtype, const uint8_t da[6], const uint8_t* tlvs, uint32_t tlvLen, uint8_t ch) {
    if (!fChanOpen || !fTxFrameBuf || fStopping) return;
    // Check if host is listening before spending work building the frame
    unsigned long in = 0, out = 0;
    unsigned int st = linux64_chan_state(fChanNum, &in, &out);
    if (!(st & LINUX64_CHAN_OPEN) || (st & LINUX64_CHAN_HUP)) return;

    uint8_t* f = fTxFrameBuf;
    uint32_t pos = 0;
    // 24-byte 802.11 Management Action frame header
    bzero(f, 24);
    f[0] = 0xd0; // Action
    memcpy(f + 4, da, 6);
    memcpy(f + 10, fSelfMac, 6);
    memcpy(f + 16, fBssid, 6);
    uint16_t sc = (uint16_t)((fMgmtSeq++ & 0xfff) << 4);
    f[22] = (uint8_t)(sc & 0xff);
    f[23] = (uint8_t)(sc >> 8);
    pos = 24;

    // 16-byte Apple AWDL Action header: 7f 00 17 f2 08 10 <subtype> 00 <phyTx u32> <targetTx u32>
    uint32_t t = (uint32_t)nowUs();
    f[pos + 0] = 0x7f;
    f[pos + 1] = 0x00;
    f[pos + 2] = 0x17;
    f[pos + 3] = 0xf2;
    f[pos + 4] = 0x08;
    f[pos + 5] = 0x10;
    f[pos + 6] = subtype;
    f[pos + 7] = 0x00;
    put<uint32_t>(f, pos + 8, t);
    put<uint32_t>(f, pos + 12, t);
    pos += 16;

    // Check whether TLV 4 (Sync Parameters) is already present in tlvs
    bool hasTlv4 = false;
    for (uint32_t p = 0; p + 3 <= tlvLen; ) {
        uint16_t tl = (uint16_t)(tlvs[p + 1] | (tlvs[p + 2] << 8));
        if (p + 3 + tl > tlvLen) break;
        if (tlvs[p] == 4) { hasTlv4 = true; break; }
        p += 3 + tl;
    }

    if (!hasTlv4) {
        // Synthesize AWDL v3.4 TLV 4 with OpClass channel sequence (encoding=3, 2B/slot: [ch, opclass]):
        // 3B TLV hdr + 33B fixed sync params + 38B OpClass seq + 2B pad = 76 bytes (payload len 73)
        uint8_t tlv4[76];
        bzero(tlv4, sizeof(tlv4));
        tlv4[0] = 4;
        tlv4[1] = 73; tlv4[2] = 0;
        uint8_t* b = tlv4 + 3;
        b[0] = ch;
        put<uint16_t>(b, 1, 16);
        b[3] = ch;
        b[4] = 0;
        put<uint16_t>(b, 5, 16);
        put<uint16_t>(b, 7, 110);
        put<uint16_t>(b, 9, 0x1800);
        put<uint16_t>(b, 11, 16);
        put<uint16_t>(b, 13, 16);
        put<uint16_t>(b, 15, 16);
        b[17] = 3; b[18] = 3; b[19] = 3; b[20] = 3;
        bool haveTop = false;
        for (int i = 0; i < 6; i++) haveTop |= (fTopMaster[i] != 0);
        memcpy(b + 21, haveTop ? fTopMaster : fSelfMac, 6);
        b[27] = (uint8_t)(fPresenceMode ? fPresenceMode : 4);
        b[28] = 0;
        put<uint16_t>(b, 29, fAwSeq);
        put<uint16_t>(b, 31, fAwSeq);
        b[33] = 15;   // 16 entries
        b[34] = 3;    // OpClass encoding (2B/entry: [ch, opclass])
        b[35] = 0;    // duplicate count
        b[36] = 3;    // step count (4 AWs)
        b[37] = 0xff; b[38] = 0xff; // fill
        for (int i = 0; i < 16; i++) {
            uint8_t sc = fSlotCh[i];
            if (sc) {
                b[39 + 2 * i] = sc;
                b[39 + 2 * i + 1] = (sc <= 14) ? 0x51 : 0x80;
            }
        }
        memcpy(f + pos, tlv4, sizeof(tlv4));
        pos += sizeof(tlv4);
    }

    if (tlvs && tlvLen > 0 && pos + tlvLen <= XNU_AWDL_MAX_PAYLOAD) {
        memcpy(f + pos, tlvs, tlvLen);
        pos += tlvLen;
    }

    uint8_t flags = (subtype == 0) ? XNU_AWDL_FLAG_PSF : XNU_AWDL_FLAG_MIF;
    if (!(da[0] & 1)) flags |= XNU_AWDL_FLAG_UNICAST;
    if (sendHostMsg(XNU_AWDL_MSG_ACTION, ch, 0, flags, f, (uint16_t)pos)) {
        fTxAfCount++;
        if (fTxAfCount <= 4)
            IOLog("XnuWiFi[awdl0]: TX AF #%u sub=%u ch=%u len=%u\n", fTxAfCount, subtype, ch, pos);
    }
}

uint32_t XnuAWDLInterface::submitDataPackets(IOSkywalkPacket* const* pkts, uint32_t count) {
    if (!fDpEnabled || !fTxFrameBuf || !pkts || count == 0) return 0;
    static const uint8_t kSnap[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00 };
    uint32_t used = 0;
    uint8_t ch = fEndCh ? fEndCh : (uint8_t)kDefaultChannel;

    for (; used < count && fTxPendingN < 64; used++) {
        IOSkywalkPacket* p = pkts[used];
        if (!p) break;
        bool single = (p->getPacketBufferCount() == 1);
        uint32_t len = p->getDataLength();
        uint32_t bsz = single ? p->getBufferSize() : 0;
        uint16_t off = single ? p->getDataOffset() : 0;
        const uint8_t* e = single ? (const uint8_t*)p->getDataVirtualAddress() : nullptr;
        if (e && len >= 14 && off <= bsz && len <= bsz - off && (40 + (len - 14)) <= XNU_AWDL_MAX_PAYLOAD) {
            e += off;
            uint8_t* f = fTxFrameBuf;
            bzero(f, 24);
            f[0] = 0x08; // 802.11 Data
            memcpy(f + 4, e, 6);          // DA
            memcpy(f + 10, fSelfMac, 6);  // SA
            memcpy(f + 16, fBssid, 6);    // BSSID
            uint16_t sc = (uint16_t)((fDataSeq & 0xfff) << 4);
            f[22] = (uint8_t)(sc & 0xff);
            f[23] = (uint8_t)(sc >> 8);
            memcpy(f + 24, kSnap, 8);
            f[32] = 0x03;
            f[33] = 0x04;
            f[34] = (uint8_t)(fDataSeq & 0xff);
            f[35] = (uint8_t)(fDataSeq >> 8);
            f[36] = 0;
            f[37] = 0;
            f[38] = e[12];
            f[39] = e[13];
            memcpy(f + 40, e + 14, len - 14);
            fDataSeq++;

            uint16_t flen = (uint16_t)(40 + (len - 14));
            bool unicast = !(e[0] & 1);
            if (sendHostMsg(XNU_AWDL_MSG_DATA, ch, 0, unicast ? XNU_AWDL_FLAG_UNICAST : 0, f, flen)) {
                fTxDataCount++;
                if (unicast) touchUnicastLinkActivity(true);
                if (fTxDataCount <= 6)
                    IOLog("XnuWiFi[awdl0]: TX DATA #%u len=%u da=%02x:%02x:%02x:%02x:%02x:%02x et=%02x%02x\n",
                          fTxDataCount, len, e[0], e[1], e[2], e[3], e[4], e[5], e[12], e[13]);
            }
        }
        fTxPending[fTxPendingN++] = p;
    }
    return used;
}

void XnuAWDLInterface::dpTimerFired(OSObject* owner, IOTimerEventSource*) {
    if (auto* self = (XnuAWDLInterface*)owner) self->onDatapathTick();
}

void XnuAWDLInterface::drainRxQueue() {
    if (!fChanRxLock || !fRxQueue || !fRxScratch || fStopping) return;
    for (int i = 0; i < 32; i++) {
        bool have = false;
        IOLockLock(fChanRxLock);
        if (fRxQTail != fRxQHead) {
            uint32_t idx = fRxQTail % kRxQueueSlots;
            fRxScratch->hdr = fRxQueue[idx].hdr;
            if (fRxScratch->hdr.payloadLen > 0)
                memcpy(fRxScratch->data, fRxQueue[idx].data, fRxScratch->hdr.payloadLen);
            fRxQTail++;
            have = true;
        }
        IOLockUnlock(fChanRxLock);
        if (!have) break;
        if (fRxScratch->hdr.type == XNU_AWDL_MSG_ACTION) {
            deliverRxActionFrame(fRxScratch->data, fRxScratch->hdr.payloadLen,
                                 fRxScratch->hdr.channel, fRxScratch->hdr.rssi, fRxScratch->hdr.tsUs);
        } else if (fRxScratch->hdr.type == XNU_AWDL_MSG_DATA) {
            deliverRxDataFrame(fRxScratch->data, fRxScratch->hdr.payloadLen);
        }
    }
}

void XnuAWDLInterface::onDatapathTick() {
    if (!fDpEnabled || fStopping) return;
    drainRxQueue();
    while (fTxPendingN > 0 && fTxComp) {
        IOReturn r = fTxComp->enqueuePackets(fTxPending, 1, 0);
        if (r != kIOReturnSuccess) break;
        fTxPendingN--;
        if (fTxPendingN > 0)
            memmove(fTxPending, fTxPending + 1, fTxPendingN * sizeof(fTxPending[0]));
    }
    if (fTxSub) fTxSub->requestDequeue(nullptr, 1);
    if (fDpTimer) fDpTimer->setTimeoutMS(4);
}

void XnuAWDLInterface::deliverRxActionFrame(const uint8_t* frame, uint32_t len, uint8_t ch, int8_t rssi, uint32_t tsUs) {
    if (!frame || len < 24 + 16 || len > kAwdlRxBufCap + 24) return;
    const uint8_t* sa = frame + 10;
    if (memcmp(sa, fSelfMac, 6) == 0) return; // ignore self echo
    const uint8_t* body = frame + 24;
    uint32_t bodyLen = len - 24;
    if (body[0] != 0x7f || body[1] != 0x00 || body[2] != 0x17 || body[3] != 0xf2 || body[4] != 0x08) return;

    if (!gAwdlRxPool) {
        IO80211BufferPoolOptions opts{};
        bzero(&opts, sizeof(opts));
        opts.count = kAwdlRxPoolCount;
        opts.size = kAwdlRxBufCap;
        opts.name = "XnuAWDLRx";
        gAwdlRxPool = IO80211DynamicBufferPool::withOptions(&opts);
        if (!gAwdlRxPool) {
            IOLog("XnuWiFi[awdl0]: IO80211DynamicBufferPool::withOptions failed\n");
            return;
        }
    }
    IO80211Buffer* buf = gAwdlRxPool->getBuffer();
    if (!buf) return;
    buf->writeBytes(0, body, bodyLen);
    buf->setLength(bodyLen);

    AwdlActFrmHdr hdr{};
    bzero(&hdr, sizeof(hdr));
    memcpy(hdr.sa, sa, 6);
    uint8_t useCh = ch ? ch : (uint8_t)kDefaultChannel;
    hdr.chVersion = 1;
    hdr.channel = useCh;
    hdr.chFlags = chanFlags(useCh);
    hdr.rate = 12;
    hdr.rssi = (rssi < 0) ? (int32_t)rssi : -45;
    hdr.rxTime = tsUs ? tsUs : (uint32_t)nowUs();

    fRxAfCount++;
    if (fRxAfCount <= 8 || (fRxAfCount % 200) == 0)
        IOLog("XnuWiFi[awdl0]: RX AF #%u sub=%u ch=%u rssi=%d len=%u sa=%02x:%02x:%02x:%02x:%02x:%02x\n",
              fRxAfCount, body[6], useCh, (int)hdr.rssi, bodyLen, sa[0], sa[1], sa[2], sa[3], sa[4], sa[5]);

    bpfTapInput(buf, kAwdlBpfTypeActionFrame, &hdr, sizeof(hdr));
}

void XnuAWDLInterface::deliverRxDataFrame(const uint8_t* frame, uint32_t len) {
    if (!fDpEnabled || !fPool || !fRxComp || !frame || len < 24) return;
    uint32_t hl = (frame[0] & 0x80) ? 26 : 24;
    if ((frame[0] & 0x80) && (frame[1] & 0x80)) hl += 4;
    if (len < hl + 16) return;
    if (frame[hl + 8] != 0x03 || frame[hl + 9] != 0x04) return;

    const uint8_t* da = frame + 4;
    const uint8_t* sa = frame + 10;
    if (!(da[0] & 1) && memcmp(da, fSelfMac, 6) != 0) return;
    if (memcmp(sa, fSelfMac, 6) == 0) return;

    const uint8_t* pl = frame + hl + 16;
    uint32_t plen = len - (hl + 16);
    if (frame[hl + 14] == 0x86 && frame[hl + 15] == 0xdd && plen >= 40) {
        uint32_t ipLen = 40 + (((uint32_t)pl[4] << 8) | pl[5]);
        if (ipLen <= plen) plen = ipLen;
    }
    uint32_t elen = 14 + plen;

    IOSkywalkPacket* p = nullptr;
    IOReturn r = fPool->allocatePacket(1, &p, 1);
    if (r != kIOReturnSuccess || !p) return;
    r = p->prepareWithQueue(nullptr, 0, 0);
    uint8_t* dst = (r == kIOReturnSuccess && p->getPacketBufferCount() == 1)
                       ? (uint8_t*)p->getDataVirtualAddress()
                       : nullptr;
    if (!dst || p->getBufferSize() < elen) {
        r = kIOReturnNoSpace;
    } else {
        memcpy(dst, da, 6);
        memcpy(dst + 6, sa, 6);
        dst[12] = frame[hl + 14];
        dst[13] = frame[hl + 15];
        memcpy(dst + 14, pl, plen);
        r = p->setDataOffsetAndLength(0, elen);
        auto* np = static_cast<IOSkywalkNetworkPacket*>(p);
        if (r == kIOReturnSuccess) r = np->setHeadroom(0);
        if (r == kIOReturnSuccess) r = np->setLinkHeaderLength(14);
        bool bc = (da[0] & da[1] & da[2] & da[3] & da[4] & da[5]) == 0xff;
        if (r == kIOReturnSuccess && bc) r = np->setIsLinkBroadcast(true);
        else if (r == kIOReturnSuccess && (da[0] & 1)) r = np->setIsLinkMulticast(true);
        if (r == kIOReturnSuccess) r = np->setRxChecksumInfo(0, 0);
        if (r == kIOReturnSuccess) r = fRxComp->enqueuePackets(&p, 1, 0);
    }
    if (r != kIOReturnSuccess) {
        fPool->deallocatePacket(p);
        return;
    }
    fRxDataCount++;
    if (!(da[0] & 1)) touchUnicastLinkActivity(false);
    if (fRxDataCount <= 6)
        IOLog("XnuWiFi[awdl0]: RX DATA #%u len=%u sa=%02x:%02x:%02x:%02x:%02x:%02x et=%02x%02x\n",
              fRxDataCount, elen, sa[0], sa[1], sa[2], sa[3], sa[4], sa[5], dst[12], dst[13]);
}

void XnuAWDLInterface::reopenChanCall(thread_call_param_t p0, thread_call_param_t) {
    auto* self = (XnuAWDLInterface*)p0;
    if (!self || self->fStopping) return;
    linux64_chan_close(self->fChanNum);
    IOLockLock(self->fChanRxLock);
    self->fRxStreamLen = 0;
    self->fRxQHead = 0;
    self->fRxQTail = 0;
    self->fHostWasOpen = false;
    IOLockUnlock(self->fChanRxLock);
    int err = linux64_chan_open(self->fChanNum, awdlChanEvent, self);
    self->fChanOpen = (err == 0);
    if (err == 0) {
        IOLog("XnuWiFi[awdl0]: reopened host channel %u after HUP\n", self->fChanNum);
        self->sendStateSync();
    }
}

void XnuAWDLInterface::awdlChanEvent(void* arg) {
    auto* self = (XnuAWDLInterface*)arg;
    if (!self || self->fStopping || !self->fChanRxLock) return;

    IOLockLock(self->fChanRxLock);
    unsigned long in = 0, out = 0;
    unsigned int st = linux64_chan_state(self->fChanNum, &in, &out);
    bool hostJustOpened = ((st & LINUX64_CHAN_OPEN) && !(st & LINUX64_CHAN_HUP) && !self->fHostWasOpen);
    if (hostJustOpened) self->fHostWasOpen = true;

    for (int iter = 0; iter < 32; iter++) {
        uint32_t room = kRxStreamCap - self->fRxStreamLen;
        if (room > 0 && self->fRxStream) {
            long n = linux64_chan_read(self->fChanNum, self->fRxStream + self->fRxStreamLen, room);
            if (n > 0) self->fRxStreamLen += (uint32_t)n;
        }
        bool progress = false;
        while (self->fRxStream && self->fRxStreamLen >= sizeof(XnuAwdlMsgHdr)) {
            XnuAwdlMsgHdr hdr{};
            memcpy(&hdr, self->fRxStream, sizeof(hdr));
            if (hdr.magic != XNU_AWDL_MAGIC || hdr.payloadLen > XNU_AWDL_MAX_PAYLOAD) {
                memmove(self->fRxStream, self->fRxStream + 1, --self->fRxStreamLen);
                continue;
            }
            uint32_t total = (uint32_t)sizeof(hdr) + hdr.payloadLen;
            if (self->fRxStreamLen < total) break;

            if (self->fRxQueue && (self->fRxQHead - self->fRxQTail) < kRxQueueSlots) {
                uint32_t idx = self->fRxQHead % kRxQueueSlots;
                self->fRxQueue[idx].hdr = hdr;
                if (hdr.payloadLen > 0)
                    memcpy(self->fRxQueue[idx].data, self->fRxStream + sizeof(hdr), hdr.payloadLen);
                self->fRxQHead++;
            }
            self->fRxStreamLen -= total;
            if (self->fRxStreamLen > 0)
                memmove(self->fRxStream, self->fRxStream + total, self->fRxStreamLen);
            progress = true;
        }
        st = linux64_chan_state(self->fChanNum, &in, &out);
        if (in == 0 && !progress) break;
    }

    bool needReopen = ((st & LINUX64_CHAN_HUP) && in == 0);
    IOLockUnlock(self->fChanRxLock);

    if (hostJustOpened) self->sendStateSync();
    if (needReopen && self->fReopenCall && !self->fStopping)
        thread_call_enter(self->fReopenCall);
}

IOReturn XnuAWDLInterface::handleOobRequest(const uint8_t* req, bool isAuto) {
    if (!req) return kIOReturnBadArgument;
    uint16_t len = OSReadLittleInt16(req, 0x28);
    const uint8_t* pl = *(const uint8_t* const*)(req + 0x30);
    fOobUpdates++;
    if (fOobUpdates <= 4)
        IOLog("XnuWiFi[awdl0]: OOB %s request #%u len=%u\n", isAuto ? "auto" : "oneshot", fOobUpdates, (unsigned)len);
    if (!len || !pl) {
        fMifTlvLen = 0;
        return kIOReturnSuccess;
    }
    if (len > 16 && pl[0] == 0x7f && pl[1] == 0x00 && pl[2] == 0x17 && pl[3] == 0xf2 && pl[4] == 0x08) {
        pl += 16;
        len -= 16;
    }
    if (len > sizeof(fMifTlv)) return kIOReturnNoSpace;
    memcpy(fMifTlv, pl, len);
    fMifTlvLen = len;
    const uint8_t* a = req + 0x16;
    bool zero = true;
    for (int i = 0; i < 6; i++) zero &= (a[i] == 0);
    if (isAuto || zero || (a[0] & 1) || memcmp(a, fSelfMac, 6) == 0)
        memset(fMifDa, 0xff, 6);
    else
        memcpy(fMifDa, a, 6);

    if (!isAuto) {
        uint8_t ch = fEndCh ? fEndCh : (uint8_t)kDefaultChannel;
        buildAndSendActionFrame(3, fMifDa, fMifTlv, fMifTlvLen, ch);
    }
    return kIOReturnSuccess;
}

IOReturn XnuAWDLInterface::registerAwdlInterface(const uint8_t mac[6]) {
    memcpy(fSelfMac, mac, 6);
    memcpy(fMasterAddr, mac, 6);
    memcpy(fTopMaster, mac, 6);
    memcpy(fBssid, kAwdlBssidDef, 6);

    IO80211WorkQueue* wq = getWorkQueue();
    if (!wq) {
        IOLog("XnuWiFi[awdl0]: no workQueue\n");
        return kIOReturnNotReady;
    }

    IOSkywalkPacketBufferPool::PoolOptions po{};
    po.packets0 = kAwdlPoolPkts;
    po.packets1 = kAwdlPoolPkts;
    po.bufferSize = kPoolBufSize;
    po.one = 1;
    po.zero = 0;
    po.flags = 1;
    fPool = IOSkywalkPacketBufferPool::withName("XnuAWDLPool", this, 1, &po);
    if (!fPool) {
        IOLog("XnuWiFi[awdl0]: pool creation failed\n");
        return kIOReturnNoMemory;
    }

    fTxSub  = IOSkywalkTxSubmissionQueue::withPool(fPool, kAwdlTxCap, 0, this, txSubAction, this, 0);
    fTxComp = IOSkywalkTxCompletionQueue::withPool(fPool, kAwdlTxCap, 1, this, txCompAction, this, 0);
    fRxComp = IOSkywalkRxCompletionQueue::withPool(fPool, kAwdlRxCap, 2, this, rxCompAction, this, 0);
    if (!fTxSub || !fTxComp || !fRxComp) {
        IOLog("XnuWiFi[awdl0]: queue creation failed\n");
        destroyQueues();
        return kIOReturnNoMemory;
    }

    wq->retain();
    fQueuedLoop = wq;
    IOSkywalkPacketQueue* queues[3] = { fTxSub, fTxComp, fRxComp };
    for (int i = 0; i < 3; i++) {
        IOReturn r = wq->addEventSource(queues[i]);
        if (r != kIOReturnSuccess) {
            IOLog("XnuWiFi[awdl0]: addEventSource[%d]=%#x\n", i, r);
            destroyQueues();
            return r;
        }
    }

    fTlTimer = IOTimerEventSource::timerEventSource(this, tlTimerFired);
    if (fTlTimer) wq->addEventSource(fTlTimer);
    fDpTimer = IOTimerEventSource::timerEventSource(this, dpTimerFired);
    if (fDpTimer) wq->addEventSource(fDpTimer);
    fChanTxLock = IOLockAlloc();
    fChanRxLock = IOLockAlloc();
    fReopenCall = thread_call_allocate(reopenChanCall, this);
    fRxStream   = (uint8_t*)IOMallocData(kRxStreamCap);
    fRxQueue    = (RxSlot*)IOMallocData(sizeof(RxSlot) * kRxQueueSlots);
    fRxScratch  = (RxSlot*)IOMallocData(sizeof(RxSlot));
    fTxFrameBuf = (uint8_t*)IOMallocData(XNU_AWDL_MAX_PAYLOAD);
    fTxMsgBuf   = (uint8_t*)IOMallocData(sizeof(XnuAwdlMsgHdr) + XNU_AWDL_MAX_PAYLOAD);

    IOSkywalkEthernetInterface::RegistrationInfo info{};
    if (!initRegistrationInfo(&info, 1, sizeof(info))) {
        IOLog("XnuWiFi[awdl0]: initRegistrationInfo failed\n");
        destroyQueues();
        return kIOReturnError;
    }
    static const char kAwdlPrefix[] = "awdl";
    put<uint32_t>(&info, 0x0c, 3);
    put<uint32_t>(&info, 0x14, 2);
    put<uint32_t>(&info, 0x24, 0x80);
    put<uint32_t>(&info, 0x28, 0x80);
    put<uint64_t>(&info, 0x30, (uint64_t)(uintptr_t)kAwdlPrefix);
    put<uint32_t>(&info, 0x38, 0);        // awdl0
    put<uint16_t>(&info, 0x3c, 0x40);     // headroom
    put<uint32_t>(&info, 0x40, 4);
    put<uint32_t>(&info, 0x48, get<uint32_t>(&info, 0x48) - 0x40);
    put<uint32_t>(&info, 0x4c, get<uint32_t>(&info, 0x4c) - 0x40);
    memcpy((uint8_t*)&info + 0x108, mac, 6);

    IOReturn rr = registerEthernetInterface(&info, queues, 3, fPool, fPool, 0);
    IOLog("XnuWiFi[awdl0]: registerEthernetInterface=%#x\n", rr);
    if (rr != kIOReturnSuccess) {
        destroyQueues();
        return rr;
    }

    fChanNum = XNU_AWDL_CHAN;
    int cerr = linux64_chan_open(fChanNum, awdlChanEvent, this);
    if (cerr == -19) { // -ENODEV: loaded fki.ko has 2 channels -> fall back to channel 1
        fChanNum = 1;
        cerr = linux64_chan_open(fChanNum, awdlChanEvent, this);
    }
    fChanOpen = (cerr == 0);
    IOLog("XnuWiFi[awdl0]: host channel %u open=%d\n", fChanNum, cerr);
    if (fChanOpen) sendStateSync();
    return kIOReturnSuccess;
}

IOReturn XnuAWDLInterface::enable(uint32_t options) {
    IOReturn r = IO80211AWDLProtocol::enable(options);
    if (r == kIOReturnSuccess && !fDpEnabled) {
        if (fTxComp) fTxComp->enable();
        if (fRxComp) fRxComp->enable();
        if (fTxSub)  fTxSub->enable();
        fDpEnabled = true;
        setRunningState(true);
        if (fDpTimer) fDpTimer->setTimeoutMS(4);
        sendStateSync();
        IOLog("XnuWiFi[awdl0]: datapath enabled\n");
    }
    return r;
}

IOReturn XnuAWDLInterface::disable(uint32_t options) {
    if (fDpEnabled) {
        fDpEnabled = false;
        setRunningState(false);
        if (fTxSub) fTxSub->disable();
    }
    if (fDpTimer) fDpTimer->cancelTimeout();
    if (fTlTimer) fTlTimer->cancelTimeout();
    sendStateSync();
    return IO80211AWDLProtocol::disable(options);
}

IOReturn XnuAWDLInterface::setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled* d) {
    fSyncEnabled = d ? get<uint32_t>(d, 8) : 1;
    IOLog("XnuWiFi[awdl0]: setAWDL_SYNC_ENABLED=%u\n", fSyncEnabled);
    if (fSyncEnabled) {
        if (!fDpEnabled) {
            if (fTxComp) fTxComp->enable();
            if (fRxComp) fRxComp->enable();
            if (fTxSub)  fTxSub->enable();
            fDpEnabled = true;
            setRunningState(true);
            if (fDpTimer) fDpTimer->setTimeoutMS(4);
        }
        fEndPending = false;
        if (fTlTimer) fTlTimer->setTimeoutMS(65);
    } else {
        if (fTlTimer) fTlTimer->cancelTimeout();
        fEndPending = false;
    }
    sendStateSync();
    return kIOReturnSuccess;
}

void XnuAWDLInterface::tlTimerFired(OSObject* owner, IOTimerEventSource*) {
    if (auto* self = (XnuAWDLInterface*)owner) self->onTimelineTick();
}

void XnuAWDLInterface::onTimelineTick() {
    if (!fSyncEnabled || fStopping) return;
    IO80211Controller* ctl = getController();
    if (!ctl) return;

    uint64_t now = nowUs();
    if (fEndPending) {
        AwdlAwEnd end{};
        end.channel = fEndCh;
        end.timeUs = (uint32_t)fEndUs;
        ctl->postMessage(this, kAwdlMsgAwEnd, &end, sizeof(end), true);
        fEndPending = false;
    }

    uint32_t slot = (fAwSeq / kAwdlAwPerEaw) & 0xf;
    uint8_t ch = fSlotCh[slot] ? fSlotCh[slot] : (uint8_t)kDefaultChannel;

    AwdlAwStart start{};
    start.seq = fAwSeq;
    start.role = fRole ? fRole : 1;
    memcpy(start.master, fMasterAddr, 6);
    memcpy(start.topMaster, fTopMaster, 6);
    start.startUsBe = OSSwapHostToBigInt32((uint32_t)now);
    start.chVersion = 1;
    start.channel = ch;
    start.chFlags = chanFlags(ch);
    ctl->postMessage(this, kAwdlMsgAwStart, &start, sizeof(start), true);

    // Emit PSF and periodic MIF over host channel 2
    static const uint8_t kBcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    if (fPsfTlvLen > 0)
        buildAndSendActionFrame(0, kBcast, fPsfTlv, fPsfTlvLen, ch);
    if (fMifTlvLen > 0)
        buildAndSendActionFrame(3, fMifDa, fMifTlv, fMifTlvLen, ch);

    fEndPending = true;
    fEndCh = ch;
    fEndUs = now;
    fAwSeq = (uint16_t)(fAwSeq + kAwdlAwPerEaw);
    fAwTicks++;

    if (fTlTimer) fTlTimer->setTimeoutUS(kAwdlAwPerEaw * kAwdlAwUs);
}

void XnuAWDLInterface::destroyQueues() {
    fStopping = true;
    if (fChanOpen) {
        linux64_chan_close(fChanNum);
        fChanOpen = false;
    }
    if (fReopenCall) {
        thread_call_cancel_wait(fReopenCall);
        thread_call_free(fReopenCall);
        fReopenCall = nullptr;
    }
    if (fDpTimer) {
        fDpTimer->cancelTimeout();
        if (fQueuedLoop) fQueuedLoop->removeEventSource(fDpTimer);
        safeRel(fDpTimer); fDpTimer = nullptr;
    }
    if (fTlTimer) {
        fTlTimer->cancelTimeout();
        if (fQueuedLoop) fQueuedLoop->removeEventSource(fTlTimer);
        safeRel(fTlTimer); fTlTimer = nullptr;
    }
    IOSkywalkPacketQueue* qs[3] = { fTxSub, fTxComp, fRxComp };
    for (int i = 0; i < 3; i++) {
        if (qs[i]) {
            qs[i]->disable();
            if (fQueuedLoop) fQueuedLoop->removeEventSource(qs[i]);
            qs[i]->release();
        }
    }
    fTxSub = nullptr; fTxComp = nullptr; fRxComp = nullptr;
    safeRel(fPool); fPool = nullptr;
    safeRel(fQueuedLoop); fQueuedLoop = nullptr;
    if (fChanTxLock) { IOLockFree(fChanTxLock); fChanTxLock = nullptr; }
    if (fChanRxLock) { IOLockFree(fChanRxLock); fChanRxLock = nullptr; }
    if (fRxStream)   { IOFreeData(fRxStream, kRxStreamCap); fRxStream = nullptr; }
    if (fRxQueue)    { IOFreeData(fRxQueue, sizeof(RxSlot) * kRxQueueSlots); fRxQueue = nullptr; }
    if (fRxScratch)  { IOFreeData(fRxScratch, sizeof(RxSlot)); fRxScratch = nullptr; }
    if (fTxFrameBuf) { IOFreeData(fTxFrameBuf, XNU_AWDL_MAX_PAYLOAD); fTxFrameBuf = nullptr; }
    if (fTxMsgBuf)   { IOFreeData(fTxMsgBuf, sizeof(XnuAwdlMsgHdr) + XNU_AWDL_MAX_PAYLOAD); fTxMsgBuf = nullptr; }
}

void XnuAWDLInterface::free() {
    destroyQueues();
    IO80211AWDLProtocol::free();
}

// Clear override guards before defining XnuWiFiInfra
#undef XNU_HAVE_setMacAddress
#undef XNU_HAVE_getAWDL_SYNC_ENABLED
#undef XNU_HAVE_setAWDL_SYNC_ENABLED
#undef XNU_HAVE_getAWDL_SYNC_PARAMS
#undef XNU_HAVE_setAWDL_SYNC_PARAMS
#undef XNU_HAVE_getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE
#undef XNU_HAVE_setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE
#undef XNU_HAVE_getAWDL_MASTER_CHANNEL
#undef XNU_HAVE_setAWDL_MASTER_CHANNEL
#undef XNU_HAVE_getAWDL_SYNC_STATE
#undef XNU_HAVE_setAWDL_SYNC_STATE
#undef XNU_HAVE_getAWDL_ELECTION_PARAMS
#undef XNU_HAVE_setAWDL_ELECTION_PARAMS
#undef XNU_HAVE_getAWDL_ELECTION_METRIC
#undef XNU_HAVE_setAWDL_ELECTION_METRIC
#undef XNU_HAVE_getAWDL_ELECTION_ID
#undef XNU_HAVE_setAWDL_ELECTION_ID
#undef XNU_HAVE_getAWDL_PRESENCE_MODE
#undef XNU_HAVE_setAWDL_PRESENCE_MODE
#undef XNU_HAVE_setAWDL_BSSID
#undef XNU_HAVE_getBSSID
#undef XNU_HAVE_setAWDL_SYNC_FRAME_TEMPLATE
#undef XNU_HAVE_setAWDL_OOB_AUTO_REQUEST
#undef XNU_HAVE_setAWDL_OOB_REQUEST
#undef XNU_HAVE_getPEER_CACHE_MAXIMUM_SIZE
#undef XNU_HAVE_setSSID
#undef XNU_HAVE_setCHANNEL
#undef XNU_HAVE_setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS
#undef XNU_HAVE_setAWDL_ELECTION_RSSI_THRESHOLDS
#undef XNU_HAVE_setPEER_CACHE_CONTROL
#undef XNU_HAVE_setAWDL_PEER_TRAFFIC_REGISTRATION
#undef XNU_HAVE_setAWDL_SECONDARY_MASTER_CHANNEL
#undef XNU_HAVE_setAWDL_AF_TX_MODE
#undef XNU_HAVE_setAWDL_MIN_RATE
#undef XNU_HAVE_setAWDL_ENCRYPTION_KEYS
#undef XNU_HAVE_setAWDL_ENCRYPTION_TYPE
#undef XNU_HAVE_setAWDL_TXCAL_PERIOD
#undef XNU_HAVE_setAWDL_AWDL_ADVERTISERS
#undef XNU_HAVE_setAWDL_DFSP_CONFIG
#undef XNU_HAVE_setAWDL_DFSP_UCSA_CONFIG
#undef XNU_HAVE_setTX_RATE
#undef XNU_HAVE_setP2P_COEX_PROTECTION
#undef XNU_HAVE_setPSF_DWELL
#undef XNU_HAVE_setAWDL_CONFIG
#undef XNU_HAVE_setAWDL_RTG_PEER_STATS_CONFIG

// ============================================================================
// XnuWiFiInfra : IO80211InfraProtocol  (en1)
// ============================================================================
class XnuWiFiInfra : public IO80211InfraProtocol {
    OSDeclareDefaultStructors(XnuWiFiInfra)
public:
    static XnuWiFiInfra* withController(IO80211Controller* ctl, uint32_t ifId, uint32_t role);
    bool startWithInfo(IO80211Controller* ctl, IOSkywalkEthernetInterface::RegistrationInfo* info);
    IOReturn enable(uint32_t options) override;
    IOReturn disable(uint32_t options) override;
    uint32_t getHardwareAssists() override { return 0; }
    uint8_t getNumTxQueues() override { return kInfraTxQueues; }
    void free() override;

    #define XNU_HAVE_setMacAddress
    IOReturn setMacAddress(mloAddrArray&) override { return kIOReturnSuccess; }

    #define XNU_HAVE_getCHANNEL
    IOReturn getCHANNEL(apple80211_channel_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 1);
        put<uint32_t>(d, 8, kDefaultChannel);
        put<uint32_t>(d, 12, 0x10u | 0x2u); // 5GHz | 20MHz
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getPOWERSAVE
    IOReturn getPOWERSAVE(apple80211_powersave_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 4, 0);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getRATE
    IOReturn getRATE(apple80211_rate_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 8, 866);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getOP_MODE
    IOReturn getOP_MODE(apple80211_opmode_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 1); // APPLE80211_M_STA
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getRSSI
    IOReturn getRSSI(apple80211_rssi_data* d) override {
        if (!d) return kIOReturnBadArgument;
        bzero((uint8_t*)d + 4, 0x30);
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 1);
        put<int32_t>(d, 0x0c, -45);
        put<int32_t>(d, 0x1c, -45);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getNSS
    IOReturn getNSS(apple80211_nss_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0, 1);
        put<uint32_t>(d, 4, 2);
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_getSUPPORTED_CHANNELS
    IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data* d) override {
        return fillSupportedChannels(d);
    }

    #define XNU_HAVE_getHW_SUPPORTED_CHANNELS
    IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data* d) override {
        return fillSupportedChannels(d);
    }

    #define XNU_HAVE_getHT_CAPABILITY
    IOReturn getHT_CAPABILITY(apple80211_ht_capability* d) override {
        if (!d) return kIOReturnBadArgument;
        uint8_t* b = (uint8_t*)d;
        bzero(b + 4, 28);
        put<uint32_t>(d, 0, 1);
        b[4] = 0x2d; // HT Capabilities IE
        b[5] = 0x1a; // length 26
        uint16_t cap = 0x0001 | 0x0002 | 0x000c | 0x0020 | 0x0040 | 0x0080 | 0x0100 | 0x0800;
        b[6] = (uint8_t)(cap & 0xff);
        b[7] = (uint8_t)(cap >> 8);
        b[8] = 0x03 | (6 << 2);
        b[9] = 0xff;
        b[10] = 0xff;
        b[21] = 0x01;
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setUSB_HOST_NOTIFICATION
    IOReturn setUSB_HOST_NOTIFICATION(apple80211_usb_host_notification_data* d) override {
        return d ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    #define XNU_HAVE_setOS_FEATURE_FLAGS
    IOReturn setOS_FEATURE_FLAGS(apple80211_feature_flags* d) override {
        return d ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    #define XNU_HAVE_setINFRA_ENUMERATED
    IOReturn setINFRA_ENUMERATED(apple80211_infra_enumerated* d) override {
        return d ? kIOReturnSuccess : kIOReturnError;
    }

    #define XNU_HAVE_setWCL_SCAN_REQ
    IOReturn setWCL_SCAN_REQ(apple80211ScanRequest*) override {
        if (fCtl) {
            uint32_t st = 0;
            fCtl->postMessage(this, 0xed, &st, sizeof(st), true); // scan done (async)
        }
        return kIOReturnSuccess;
    }

    #define XNU_HAVE_setWCL_SCAN_ABORT
    IOReturn setWCL_SCAN_ABORT(void*) override { return kIOReturnSuccess; }

    #define XNU_HAVE_setVIRTUAL_IF_CREATE
    IOReturn setVIRTUAL_IF_CREATE(apple80211_virt_if_create_data* d) override;

    #include "XnuWiFiInfraStubs.inc"

private:
    static uint32_t txSubAction(OSObject* owner, IOSkywalkTxSubmissionQueue*, IOSkywalkPacket* const* pkts, uint32_t count, void*);
    static uint32_t rxSubAction(OSObject*, IOSkywalkRxSubmissionQueue*, IOSkywalkPacket* const*, uint32_t, void*) { return 0; }
    static uint32_t txCompAction(OSObject*, IOSkywalkTxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*) { return 0; }
    static uint32_t rxCompAction(OSObject*, IOSkywalkRxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*) { return 0; }
    static void linkTimerFired(OSObject* owner, IOTimerEventSource*);
    void destroyQueues();

    IO80211Controller* fCtl = nullptr;
    IOSkywalkPacketBufferPool* fPool = nullptr;
    IOSkywalkRxSubmissionQueue* fRxSub = nullptr;
    IOSkywalkTxSubmissionQueue* fTxSub[kInfraTxQueues] = {};
    IOSkywalkTxCompletionQueue* fTxComp = nullptr;
    IOSkywalkRxCompletionQueue* fRxComp = nullptr;
    IO80211WorkQueue* fQueuedLoop = nullptr;
    IOTimerEventSource* fLinkTimer = nullptr;
    XnuAWDLInterface* fAwdlVif = nullptr;
    bool fDpEnabled = false;
    bool fLinkPosted = false;
};
OSDefineMetaClassAndStructors(XnuWiFiInfra, IO80211InfraProtocol)

uint32_t XnuWiFiInfra::txSubAction(OSObject* owner, IOSkywalkTxSubmissionQueue*, IOSkywalkPacket* const* pkts, uint32_t count, void*) {
    auto* self = (XnuWiFiInfra*)owner;
    if (!self || !self->fTxComp || !pkts || count == 0) return 0;
    self->fTxComp->enqueuePackets(pkts, count, 0);
    return count;
}

XnuWiFiInfra* XnuWiFiInfra::withController(IO80211Controller* ctl, uint32_t ifId, uint32_t role) {
    auto* ifc = OSTypeAlloc(XnuWiFiInfra);
    if (!ifc) return nullptr;
    if (!ifc->init()) { ifc->release(); return nullptr; }
    IOEthernetAddress mac{};
    if (ctl->getHardwareAddress(&mac) != kIOReturnSuccess ||
        !ifc->IO80211SkywalkInterface::init(ctl, (ether_addr*)&mac)) {
        ifc->release();
        return nullptr;
    }
    ifc->setInterfaceRole(role);
    ifc->setInterfaceId(ifId);
    ifc->fCtl = ctl;
    if (!ifc->attach(ctl)) { ifc->release(); return nullptr; }
    return ifc;
}

bool XnuWiFiInfra::startWithInfo(IO80211Controller* ctl, IOSkywalkEthernetInterface::RegistrationInfo* info) {
    fCtl = ctl;
    if (!info) return false;
    deferBSDAttach(true);
    if (!IO80211InfraProtocol::start(ctl)) {
        IOLog("XnuWiFi[en1]: IO80211InfraInterface::start failed\n");
        return false;
    }

    IO80211WorkQueue* wq = getWorkQueue();
    if (!wq) {
        IOLog("XnuWiFi[en1]: getWorkQueue NULL\n");
        return false;
    }

    IOSkywalkPacketBufferPool::PoolOptions po{};
    po.packets0 = kInfraPoolPkts;
    po.packets1 = kInfraPoolPkts;
    po.bufferSize = kPoolBufSize;
    po.one = 1;
    po.zero = 0;
    po.flags = 1;
    fPool = IOSkywalkPacketBufferPool::withName("XnuWiFiPool", this, 1, &po);
    if (!fPool) return false;

    fRxSub = IOSkywalkRxSubmissionQueue::withPool(fPool, kInfraRxCap, 0, 0, this, rxSubAction, this, 0);
    for (uint32_t i = 0; i < kInfraTxQueues; i++) {
        fTxSub[i] = IOSkywalkTxSubmissionQueue::withPool(fPool, kInfraTxCap, i, this, txSubAction, this, 0);
        if (!fTxSub[i]) { destroyQueues(); return false; }
    }
    fTxComp = IOSkywalkTxCompletionQueue::withPool(fPool, kInfraTxCap, kInfraTxQueues, this, txCompAction, this, 0);
    fRxComp = IOSkywalkRxCompletionQueue::withPool(fPool, kInfraRxCap, kInfraTxQueues + 1, this, rxCompAction, this, 0);
    if (!fRxSub || !fTxComp || !fRxComp) { destroyQueues(); return false; }

    IOSkywalkPacketQueue* queues[kInfraTxQueues + 2];
    uint32_t n = 0;
    for (uint32_t i = 0; i < kInfraTxQueues; i++) queues[n++] = fTxSub[i];
    queues[n++] = fTxComp;
    queues[n++] = fRxComp;

    wq->retain();
    fQueuedLoop = wq;
    for (uint32_t i = 0; i < n; i++) {
        IOReturn r = wq->addEventSource(queues[i]);
        if (r != kIOReturnSuccess) {
            IOLog("XnuWiFi[en1]: addEventSource[%u]=%#x\n", i, r);
            destroyQueues();
            return false;
        }
    }

    fLinkTimer = IOTimerEventSource::timerEventSource(this, linkTimerFired);
    if (fLinkTimer) wq->addEventSource(fLinkTimer);

    uint16_t hr = get<uint16_t>(info, 0x3c);
    put<uint32_t>(info, 0x48, get<uint32_t>(info, 0x48) - hr);
    put<uint32_t>(info, 0x4c, get<uint32_t>(info, 0x4c) - hr);

    IOReturn rr = registerInfraEthernetInterface(info, queues, n, fPool, fPool);
    IOLog("XnuWiFi[en1]: registerInfraEthernetInterface=%#x\n", rr);
    if (rr != kIOReturnSuccess) {
        destroyQueues();
        return false;
    }

    registerService(kIOServiceAsynchronous);
    setRunningState(false);
    return true;
}

IOReturn XnuWiFiInfra::enable(uint32_t options) {
    IOReturn r = IO80211InfraProtocol::enable(options);
    if (r == kIOReturnSuccess && !fDpEnabled) {
        if (fTxComp) fTxComp->enable();
        if (fRxComp) fRxComp->enable();
        for (uint32_t i = 0; i < kInfraTxQueues; i++) if (fTxSub[i]) fTxSub[i]->enable();
        fDpEnabled = true;
        setRunningState(true);
        if (fLinkTimer) fLinkTimer->setTimeoutMS(1000);
        IOLog("XnuWiFi[en1]: interface enabled\n");
    }
    return r;
}

IOReturn XnuWiFiInfra::disable(uint32_t options) {
    if (fDpEnabled) {
        fDpEnabled = false;
        setRunningState(false);
        for (uint32_t i = 0; i < kInfraTxQueues; i++) if (fTxSub[i]) fTxSub[i]->disable();
    }
    if (fLinkTimer) fLinkTimer->cancelTimeout();
    return IO80211InfraProtocol::disable(options);
}

void XnuWiFiInfra::linkTimerFired(OSObject* owner, IOTimerEventSource*) {
    auto* self = (XnuWiFiInfra*)owner;
    if (!self || !self->fDpEnabled || !self->fCtl) return;
    if (!self->fLinkPosted) {
        self->fLinkPosted = true;
        self->fCtl->setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive,
                                  self->fCtl->getSelectedMedium(), 866000000ULL);
        self->IO80211InfraInterface::setLinkState(kIO80211NetworkLinkUp, 0, false, 0, 0);
        self->reportLinkQuality(100);
        IOLog("XnuWiFi[en1]: virtual Wi-Fi link UP (ch %u, RSSI -45, LQM 100)\n", kDefaultChannel);
    } else {
        self->reportLinkQuality(100);
    }
    if (self->fLinkTimer) self->fLinkTimer->setTimeoutMS(2000);
}

IOReturn XnuWiFiInfra::setVIRTUAL_IF_CREATE(apple80211_virt_if_create_data* d) {
    auto* data = (VirtIfCreateData*)d;
    if (!data) return kIOReturnBadArgument;
    IOLog("XnuWiFi[en1]: setVIRTUAL_IF_CREATE role=%u\n", (unsigned)data->role);
    if (data->role != 6) return kIOReturnUnsupported;
    if (fAwdlVif) {
        const char* n = fAwdlVif->getBSDName();
        strlcpy((char*)data->bsd_name, (n && *n) ? n : "awdl0", 15);
        return kIOReturnSuccess;
    }

    auto* vif = OSTypeAlloc(XnuAWDLInterface);
    if (!vif) return kIOReturnNoMemory;

    uint8_t mac[6];
    if (!parseMacBootArg("xnu_awdl_mac", mac)) {
        memcpy(mac, data->mac, 6);
        bool zero = true;
        for (int i = 0; i < 6; i++) if (mac[i]) zero = false;
        if (zero) memcpy(mac, kDefaultAwdlMac, 6);
    }

    if (!vif->init(fCtl, (ether_addr*)mac, 6, "awdl")) {
        IOLog("XnuWiFi[awdl0]: vif->init failed\n");
        vif->release();
        return kIOReturnError;
    }
    if (!vif->attach(fCtl)) {
        IOLog("XnuWiFi[awdl0]: vif->attach failed\n");
        vif->release();
        return kIOReturnError;
    }

    vif->deferBSDAttach(true);
    if (!vif->start(fCtl)) {
        IOLog("XnuWiFi[awdl0]: vif->start failed\n");
        vif->detach(fCtl);
        vif->release();
        return kIOReturnError;
    }

    IOReturn rr = vif->registerAwdlInterface(mac);
    if (rr != kIOReturnSuccess) {
        vif->stop(fCtl);
        vif->detach(fCtl);
        vif->release();
        return rr;
    }

    vif->registerService(kIOServiceAsynchronous);
    vif->setRunningState(false);
    fCtl->setAwdlInterface(vif);
    fAwdlVif = vif;
    vif->deferBSDAttach(false);

    const char* n = vif->getBSDName();
    strlcpy((char*)data->bsd_name, (n && *n) ? n : "awdl0", 15);
    IOLog("XnuWiFi[awdl0]: created virtual interface %s MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
          (char*)data->bsd_name, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return kIOReturnSuccess;
}

void XnuWiFiInfra::destroyQueues() {
    if (fLinkTimer) {
        fLinkTimer->cancelTimeout();
        if (fQueuedLoop) fQueuedLoop->removeEventSource(fLinkTimer);
        safeRel(fLinkTimer); fLinkTimer = nullptr;
    }
    for (uint32_t i = 0; i < kInfraTxQueues; i++) {
        if (fTxSub[i]) {
            fTxSub[i]->disable();
            if (fQueuedLoop) fQueuedLoop->removeEventSource(fTxSub[i]);
            fTxSub[i]->release();
            fTxSub[i] = nullptr;
        }
    }
    if (fTxComp) {
        fTxComp->disable();
        if (fQueuedLoop) fQueuedLoop->removeEventSource(fTxComp);
        fTxComp->release(); fTxComp = nullptr;
    }
    if (fRxComp) {
        fRxComp->disable();
        if (fQueuedLoop) fQueuedLoop->removeEventSource(fRxComp);
        fRxComp->release(); fRxComp = nullptr;
    }
    safeRel(fRxSub); fRxSub = nullptr;
    safeRel(fPool); fPool = nullptr;
    safeRel(fQueuedLoop); fQueuedLoop = nullptr;
}

void XnuWiFiInfra::free() {
    destroyQueues();
    safeRel(fAwdlVif); fAwdlVif = nullptr;
    IO80211InfraProtocol::free();
}

// ============================================================================
// XnuWiFi : IO80211Controller
// ============================================================================
class XnuWiFi : public IO80211Controller {
    OSDeclareDefaultStructors(XnuWiFi)
public:
    bool init(OSDictionary* props = nullptr) override { return IO80211Controller::init(props); }
    bool start(IOService* provider) override;
    void stop(IOService* provider) override;
    void free() override;

    // XnuWiFi matches IOResources after XnuEthernet (so IOBSD is already up); skip
    // IONetworkController::start()'s waitForService("IOBSD") which would deadlock on IOResources.
    UInt32 getFeatures() const override {
        return IO80211Controller::getFeatures() | kIONetworkFeatureNoBSDWait;
    }

    IOReturn selectMedium(const IONetworkMedium* medium) override {
        if (!medium || medium->getType() != kIOMediumIEEE80211Auto) return kIOReturnUnsupported;
        return setSelectedMedium(medium) ? kIOReturnSuccess : kIOReturnError;
    }

    IOReturn getHardwareAddress(IOEthernetAddress* addr) override {
        if (!addr) return kIOReturnBadArgument;
        memcpy(addr, fStaMac, 6);
        return kIOReturnSuccess;
    }

    bool createWorkQueue() override {
        if (!fWorkQueue) fWorkQueue = IO80211WorkQueue::workQueue();
        return fWorkQueue != nullptr;
    }

    IO80211WorkQueue* getWorkQueue() const override { return fWorkQueue; }

    // The controller's work loop is its IO80211WorkQueue from createWorkQueue() on, as in Apple's drivers, and
    // never the provider's: IONetworkController::start() attaches _cmdGate to whatever this returns, and AWDL
    // runs reportDataPathEvents() in executeCommand() and sleeps there on the work queue
    // (IO80211WorkQueue::commandSleep). With _cmdGate on IOPlatformExpertDevice's work loop, shared with
    // XnuInput, that sleep kept the platform gate held: every HID report and WindowServer's HID threads
    // blocked behind it, and the Mac stopped taking keyboard, mouse and touch input.
    IOWorkLoop* getWorkLoop() const override {
        if (fWorkQueue) return (IOWorkLoop*)fWorkQueue;
        auto* self = const_cast<XnuWiFi*>(this);
        if (!self->fBootLoop) self->fBootLoop = IOWorkLoop::workLoop();
        return self->fBootLoop;
    }

    CCLogStream* getLogger() const override { return (CCLogStream*)fLogStream; }
    IO80211FaultReporter* getFaultReporterFromDriver() override { return fFaultReporter; }

    IOReturn isCommandProhibited(int cmd) override {
        if (isCmdAllowed(cmd)) return kIOReturnSuccess;
        if (fLoggedProhibited < 24) {
            fLoggedProhibited++;
            IOLog("XnuWiFi: prohibited ioctl cmd=%#x\n", cmd);
        }
        return kProhibited;
    }

    IOReturn handleCardSpecific(IO80211SkywalkInterface*, unsigned long, void*, bool) override {
        return kIOReturnUnsupported;
    }

    IOReturn getDRIVER_VERSION(IO80211SkywalkInterface*, apple80211_version_data* d) override {
        return fillVersion(d, "XnuWiFi 1.0");
    }

    IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface*, apple80211_version_data* d) override {
        return fillVersion(d, "MediaTek MT7925 (xnulinux)");
    }

    IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface*, apple80211_capability_data* data) override {
        if (!data) return kIOReturnBadArgument;
        uint8_t* d = (uint8_t*)data;
        bzero(d, 0x18);
        put<uint32_t>(d, 0x00, 1);
        d[0x04] = 0x6f;
        d[0x05] = 0xe6;
        d[0x06] = 0x61 | 0x10 | 0x02;
        d[0x07] = 0x04 | 0x20; // dual band (required for 5 GHz AWDL)
        d[0x08] = 0x01;        // capability 32: AWDL!
        d[0x09] = 0x40 | 0x01;
        d[0x0a] = 0x04;
        d[0x0c] = 0x01;
        d[0x0d] = 0x02;
        return kIOReturnSuccess;
    }

    IOReturn getPOWER(IO80211SkywalkInterface*, apple80211_power_data* d) override {
        if (!d) return kIOReturnBadArgument;
        put<uint32_t>(d, 0x04, 1);
        put<uint32_t>(d, 0x08, fPowerState);
        return kIOReturnSuccess;
    }

    IOReturn setPOWER(IO80211SkywalkInterface*, apple80211_power_data* d) override {
        if (!d) return kIOReturnBadArgument;
        uint32_t want = get<uint32_t>(d, 0x08);
        if (want != fPowerState) {
            fPowerState = want;
            IOLog("XnuWiFi: setPOWER=%u\n", want);
        }
        return kIOReturnSuccess;
    }

    IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface*, apple80211_country_code_data* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy((uint8_t*)d + 4, fCountryCode, 3);
        return kIOReturnSuccess;
    }

    IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface*, apple80211_country_code_data* d) override {
        if (!d) return kIOReturnBadArgument;
        memcpy(fCountryCode, (const uint8_t*)d + 4, 3);
        return kIOReturnSuccess;
    }

    IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface*, apple80211_debug_command*) override {
        return kIOReturnUnsupported;
    }

private:
    static bool isCmdAllowed(int cmd) {
        switch (cmd) {
        // Core Wi-Fi & Infra commands
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x07: case 0x08:
        case 0x0c: case 0x0f: case 0x10: case 0x13: case 0x1b: case 0x1c:
        case 0x2b: case 0x2c: case 0x33: case 0x9a: case 0xcf: case 0xd8:
        case 0xfe: case 0xff: case 0x103: case 0x161: case 0x16b: case 0x170:
        case 0x17b: case 0x188: case 0x1a9: case 0x1aa: case 0x1ab: case 0x1ac:
        case 0x1b1: case 0x1b2: case 0x1b3: case 0x1b5: case 0x1b6: case 0x1b7:
        case 0x1b9: case 0x1ba: case 0x1bb: case 0x1bc: case 0x1be: case 0x1c1:
        case 0x1c6: case 0x1cc: case 0x1d5: case 0x1eb: case 0x1f6: case 0x200:
        case 0x216:
        // VIRTUAL_IF_CREATE + AWDL protocol commands
        case 0x5e:
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: case 0x7a: case 0x7c:
        case 0x7d: case 0x7e: case 0x7f: case 0x80: case 0x81: case 0x82: case 0x83:
        case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x8a: case 0x8b:
        case 0x8f: case 0x94: case 0x95: case 0x97: case 0x9b: case 0x9e: case 0xa2:
        case 0xa3: case 0xa4: case 0xa7: case 0xc9: case 0xca: case 0xcb: case 0xcc:
        case 0xcd: case 0xd0: case 0xd5: case 0xd9: case 0xdb: case 0xdc: case 0xdf:
        case 0xe0: case 0xe1: case 0xe2: case 0xe5: case 0xe9: case 0xf4: case 0xf6:
        case 0xf7: case 0xf9: case 0xfd: case 0x106: case 0x107: case 0x125:
        case 0x152: case 0x155: case 0x156: case 0x157: case 0x158: case 0x15f:
        case 0x172: case 0x1a0: case 0x1a1: case 0x1b0: case 0x1d3: case 0x23f:
            return true;
        default:
            return false;
        }
    }

    bool makeLogger(IOService* owner);
    bool makeFaultReporter(IOService* owner);
    bool makePrimaryInterface();
    static void deferredPrimaryInit(thread_call_param_t p0, thread_call_param_t);

    IO80211WorkQueue* fWorkQueue = nullptr;
    IOWorkLoop* fBootLoop = nullptr;
    IOWorkLoop* fFaultLoop = nullptr;
    CCPipe* fLogPipe = nullptr;
    CCStream* fLogStream = nullptr;
    CCPipe* fDataPipe = nullptr;
    CCStream* fDataStream = nullptr;
    CCFaultReporter* fCCFault = nullptr;
    IO80211FaultReporter* fFaultReporter = nullptr;
    XnuWiFiInfra* fInfra = nullptr;
    thread_call_t fInitCall = nullptr;

    uint8_t  fStaMac[6] = { 0x02, 0x58, 0x4e, 0x55, 0x00, 0x02 };
    uint32_t fPowerState = 1;
    uint8_t  fCountryCode[3] = { 'U', 'S', 0 };
    uint32_t fLoggedProhibited = 0;
};
OSDefineMetaClassAndStructors(XnuWiFi, IO80211Controller)

bool XnuWiFi::makeLogger(IOService* owner) {
    uint8_t* po = (uint8_t*)IOMallocData(kCCPipeOptionsSize);
    uint8_t* so = (uint8_t*)IOMallocData(kCCStreamOptionsSize);
    bool ok = false;
    if (po && so) {
        bzero(po, kCCPipeOptionsSize);
        bzero(so, kCCStreamOptionsSize);
        put<uint32_t>(po, 0x000, 0); // CCLogPipe
        put<uint64_t>(po, 0x010, 0x10000);
        put<uint64_t>(po, 0x018, 0x6666);
        put<uint32_t>(po, 0x020, 0x3e8);
        strlcpy((char*)po + 0x024, "XnuWiFi", 0x100);
        strlcpy((char*)po + 0x124, "XnuWiFi", 0x100);
        put<uint32_t>(po, 0x224, 0x200000);
        put<uint32_t>(po, 0x228, 2);
        strlcpy((char*)po + 0x244, "WiFi", 0x100);

        put<uint32_t>(so, 0x000, 0); // CCLogStream
        put<uint32_t>(so, 0x008, 0xffffffffu);
        put<uint32_t>(so, 0x00c, 0xffffffffu);
        strlcpy((char*)so + 0x058, "XnuWiFi", 0xf0);

        fLogPipe = CCPipe::withOwnerNameCapacity(owner, kOwnerId, "XnuWiFi", (const CCPipeOptions*)po);
        if (fLogPipe)
            fLogStream = CCStream::withPipeAndName(fLogPipe, "XnuWiFi", (const CCStreamOptions*)so);
        if (fLogPipe && fLogStream)
            xnuCCPipeStartPipe(fLogPipe);
        ok = (fLogPipe != nullptr && fLogStream != nullptr);
    }
    if (po) IOFreeData(po, kCCPipeOptionsSize);
    if (so) IOFreeData(so, kCCStreamOptionsSize);
    return ok;
}

bool XnuWiFi::makeFaultReporter(IOService* owner) {
    uint8_t* po = (uint8_t*)IOMallocData(kCCPipeOptionsSize);
    uint8_t* so = (uint8_t*)IOMallocData(kCCStreamOptionsSize);
    bool ok = false;
    if (po && so && fWorkQueue) {
        bzero(po, kCCPipeOptionsSize);
        bzero(so, kCCStreamOptionsSize);
        put<uint32_t>(po, 0x000, 1); // CCDataPipe
        put<uint32_t>(po, 0x004, 2);
        put<uint64_t>(po, 0x008, 6);
        put<uint64_t>(po, 0x010, 0x40);
        strlcpy((char*)po + 0x024, "XnuWiFiFault", 0x100);
        strlcpy((char*)po + 0x124, "XnuWiFiFault", 0x100);
        strlcpy((char*)po + 0x244, "WiFi", 0x100);
        put<uint64_t>(po, 0x230, (uint64_t)(uintptr_t)owner);

        put<uint32_t>(so, 0x000, 1); // CCDataStream
        put<uint64_t>(so, 0x008, ~0ULL);

        fDataPipe = CCPipe::withOwnerNameCapacity(owner, kOwnerId, "XnuWiFiFault", (const CCPipeOptions*)po);
        if (fDataPipe)
            fDataStream = CCStream::withPipeAndName(fDataPipe, "XnuWiFiFault", (const CCStreamOptions*)so);
        if (fDataPipe && fDataStream)
            xnuCCPipeStartPipe(fDataPipe);

        fFaultLoop = IOWorkLoop::workLoop();
        IOWorkLoop* fl = fFaultLoop ? fFaultLoop : (IOWorkLoop*)fWorkQueue;
        if (fDataStream)
            fCCFault = CCFaultReporter::withStreamWorkloop((CCDataStream*)fDataStream, fl);
        if (fCCFault)
            fFaultReporter = IO80211FaultReporter::allocWithParams(fCCFault);
        ok = (fFaultReporter != nullptr);
    }
    if (po) IOFreeData(po, kCCPipeOptionsSize);
    if (so) IOFreeData(so, kCCStreamOptionsSize);
    return ok;
}

bool XnuWiFi::makePrimaryInterface() {
    auto* ifc = XnuWiFiInfra::withController(this, 0, 1);
    if (!ifc) {
        IOLog("XnuWiFi: XnuWiFiInfra::withController failed\n");
        return false;
    }
    if (!attachInterface(ifc, this)) {
        IOLog("XnuWiFi: attachInterface failed\n");
        ifc->release();
        return false;
    }

    IOSkywalkEthernetInterface::RegistrationInfo info{};
    if (!ifc->initRegistrationInfo(&info, 1, sizeof(info))) {
        IOLog("XnuWiFi: initRegistrationInfo failed\n");
        detachInterface(ifc, false);
        ifc->release();
        return false;
    }
    put<uint32_t>(&info, 0x0c, 3);
    put<uint32_t>(&info, 0x10, 1); // primary role 1
    put<uint32_t>(&info, 0x14, 2);
    put<uint32_t>(&info, 0x24, 0x80);
    put<uint32_t>(&info, 0x28, 0x80);
    put<uint16_t>(&info, 0x3c, 0x40);
    memcpy((uint8_t*)&info + 0x108, fStaMac, 6);

    if (!ifc->startWithInfo(this, &info)) {
        IOLog("XnuWiFi: startWithInfo failed\n");
        detachInterface(ifc, false);
        ifc->release();
        return false;
    }
    fInfra = ifc;
    IOReturn dr = ifc->deferBSDAttach(false);
    IOLog("XnuWiFi: primary interface started (deferBSDAttach(false)=%#x)\n", dr);
    return true;
}

void XnuWiFi::deferredPrimaryInit(thread_call_param_t p0, thread_call_param_t) {
    auto* self = (XnuWiFi*)p0;
    if (!self) return;
    if (!self->makePrimaryInterface()) {
        IOLog("XnuWiFi: primary interface failed (controller stays up)\n");
        return;
    }
    IOLog("XnuWiFi: ready (MAC %02x:%02x:%02x:%02x:%02x:%02x, ch %u, AWDL capable)\n",
          self->fStaMac[0], self->fStaMac[1], self->fStaMac[2],
          self->fStaMac[3], self->fStaMac[4], self->fStaMac[5], kDefaultChannel);
}

bool XnuWiFi::start(IOService* provider) {
    uint32_t en = 1;
    if (PE_parse_boot_argn("xnu_wifi", &en, sizeof(en)) && en == 0) {
        IOLog("XnuWiFi: disabled by xnu_wifi=0\n");
        return false;
    }
    IOLog("XnuWiFi: step1 createWorkQueue\n");
    if (!createWorkQueue()) {
        IOLog("XnuWiFi: createWorkQueue failed\n");
        return false;
    }
    IOLog("XnuWiFi: step2 makeLogger\n");
    if (!makeLogger(this)) {
        IOLog("XnuWiFi: makeLogger failed\n");
        return false;
    }
    IOLog("XnuWiFi: step3 makeFaultReporter\n");
    if (!makeFaultReporter(this)) {
        IOLog("XnuWiFi: makeFaultReporter failed\n");
        return false;
    }
    IOLog("XnuWiFi: step4 super::start\n");
    if (!IO80211Controller::start(provider)) {
        IOLog("XnuWiFi: IO80211Controller::start failed\n");
        return false;
    }
    IOLog("XnuWiFi: step5 media+register\n");

    OSDictionary* media = OSDictionary::withCapacity(1);
    IONetworkMedium* autoMed = IONetworkMedium::medium(kIOMediumIEEE80211Auto, 0);
    if (media && autoMed && IONetworkMedium::addMedium(media, autoMed)) {
        publishMediumDictionary(media);
        setSelectedMedium(autoMed);
    }
    safeRel(autoMed);
    safeRel(media);

    registerService();

    // Run primary Skywalk interface registration off the IOResources matching thread so
    // IOSkywalkNetworkInterface's waitForService("IOBSD") cannot deadlock IOResources matching.
    fInitCall = thread_call_allocate(deferredPrimaryInit, this);
    if (fInitCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(50, kMillisecondScale, &deadline);
        thread_call_enter_delayed(fInitCall, deadline);
    }
    return true;
}

void XnuWiFi::stop(IOService* provider) {
    if (fInitCall) {
        thread_call_cancel_wait(fInitCall);
        thread_call_free(fInitCall);
        fInitCall = nullptr;
    }
    if (fInfra) {
        detachInterface(fInfra, false);
        safeRel(fInfra);
        fInfra = nullptr;
    }
    IO80211Controller::stop(provider);
}

void XnuWiFi::free() {
    safeRel(fInfra); fInfra = nullptr;
    safeRel(fFaultReporter); fFaultReporter = nullptr;
    safeRel(fCCFault); fCCFault = nullptr;
    safeRel(fFaultLoop); fFaultLoop = nullptr;
    safeRel(fDataStream); fDataStream = nullptr;
    safeRel(fDataPipe); fDataPipe = nullptr;
    safeRel(fLogStream); fLogStream = nullptr;
    safeRel(fLogPipe); fLogPipe = nullptr;
    safeRel(fWorkQueue); fWorkQueue = nullptr;
    safeRel(fBootLoop); fBootLoop = nullptr;
    IO80211Controller::free();
}

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t*, void*) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t*, void*) { return KERN_SUCCESS; }
}
