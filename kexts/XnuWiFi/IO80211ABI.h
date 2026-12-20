// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated directly from macOS 27.3 (26C62) arm64e kernelcache by gen_io80211_abi.py.
// Slot numbers, PAC diversities, and class sizes match 26C62 IO80211Family and IOSkywalkFamily.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#pragma clang diagnostic pop
#include <net/ethernet.h>
#include <stdint.h>

struct ifnet_init_eparams;
struct sockaddr_dl;
struct __ifnet;
struct __mbuf;
struct task;
struct IO80211BufferOptions;
struct IO80211BufferPoolOptions {
    unsigned long count;
    unsigned long size;
    unsigned long rsvd0;
    const char*   name;
    void*         rsvd1;
    unsigned int  rsvd2;
    unsigned int  rsvd3;
    unsigned long rsvd4;
    unsigned int  rsvd5;
    unsigned int  rsvd6;
};
struct CCPipeOptions;
struct CCStreamOptions;

// By-value enum/struct types used in IO80211/IOSkywalk virtual method signatures
enum IO80211CountryCodeOp : uint32_t;
enum IO80211FeatureCode : uint32_t;
enum IO80211FlowQueueHash : uint32_t;
enum IO80211LinkState : uint32_t { kIO80211NetworkLinkUndefined = 0, kIO80211NetworkLinkDown = 1, kIO80211NetworkLinkUp = 2 };
struct apple80211_channel { uint32_t version; uint32_t channel; uint32_t flags; };
enum apple80211_wme_ac : uint32_t;
enum nicproxy_limits_info_s : uint32_t;

// Forward-declared pointer/reference types
struct FlowIdMetadata;
struct IO80211APIUserClient;
struct IO80211FlowQueue;
struct IO80211InterfaceAVCAdvisory;
struct IO80211NetworkPacket;
struct IO80211P2PSkywalkPeerManager;
struct IO80211Peer;
struct IO80211PostOffice;
struct IOSkywalkLogicalLink;
struct PacketSkywalkScratch;
struct TxCompletionEnqueueStats;
struct TxSubmissionDequeueStats;
struct appl80211_chip_diags_data;
struct appl80211_sleep_on_inactivity_config;
struct apple80211AssocCandidates;
struct apple80211ChannelInfo;
struct apple80211ScanRequest;
struct apple80211_ManagementInformationBasedot11_counters;
struct apple80211_aggressive_edca;
struct apple80211_apmode_data;
struct apple80211_associated_sleep_config;
struct apple80211_awdl_af_sec_payload_request;
struct apple80211_awdl_af_tx_mode;
struct apple80211_awdl_bssid;
struct apple80211_awdl_cap;
struct apple80211_awdl_cca;
struct apple80211_awdl_config_request;
struct apple80211_awdl_dev_stats;
struct apple80211_awdl_device_capabilities;
struct apple80211_awdl_dfsp_config;
struct apple80211_awdl_dfsp_ucsa_config;
struct apple80211_awdl_election_id;
struct apple80211_awdl_election_metric;
struct apple80211_awdl_election_params;
struct apple80211_awdl_election_rssi_thresholds;
struct apple80211_awdl_extension_state_machine_parameter;
struct apple80211_awdl_master_channel;
struct apple80211_awdl_min_rate;
struct apple80211_awdl_oob_request;
struct apple80211_awdl_peer_traffic_registration;
struct apple80211_awdl_presence_mode;
struct apple80211_awdl_psf_dwell_params;
struct apple80211_awdl_secondary_master_channel;
struct apple80211_awdl_sync_channel_sequence;
struct apple80211_awdl_sync_enabled;
struct apple80211_awdl_sync_frame_template;
struct apple80211_awdl_sync_params;
struct apple80211_awdl_sync_state;
struct apple80211_awdl_txcal_period;
struct apple80211_battery_ps_config;
struct apple80211_bcn_mute_config;
struct apple80211_beacon_info_t;
struct apple80211_beacon_msg;
struct apple80211_bg_motion_profile;
struct apple80211_bg_network;
struct apple80211_bg_params;
struct apple80211_bg_scan;
struct apple80211_bgscan_cached_network_data_list;
struct apple80211_bssid_data;
struct apple80211_btcoex_2g_chain_disable;
struct apple80211_btcoex_ext_profile;
struct apple80211_btcoex_max_nss_for_ap_data;
struct apple80211_btcoex_profile;
struct apple80211_btcoex_profile_active_data;
struct apple80211_bw_change;
struct apple80211_bypass_tx_power_cap;
struct apple80211_capability_data;
struct apple80211_cca_report;
struct apple80211_channel_data;
struct apple80211_channels_info;
struct apple80211_chip_counters_rx;
struct apple80211_chip_counters_tx;
struct apple80211_chip_error_counters_tx;
struct apple80211_chip_power_limit;
struct apple80211_chip_stats;
struct apple80211_companion_skywalk_if_create;
struct apple80211_congestion_control_indication;
struct apple80211_country_channel_data;
struct apple80211_country_code_data;
struct apple80211_crash_command;
struct apple80211_data_path_interface_stats;
struct apple80211_data_path_peer_stats;
struct apple80211_dbg_guard_time_params;
struct apple80211_debug_command;
struct apple80211_device_accessory_info;
struct apple80211_device_orientation;
struct apple80211_dhcp_renewal_data;
struct apple80211_drbg_entropy;
struct apple80211_dual_power_mode_params;
struct apple80211_dynamic_rssi_window_config;
struct apple80211_dynsar_detail;
struct apple80211_eap_filter_config;
struct apple80211_elna_power_gain;
struct apple80211_encrypt;
struct apple80211_extended_bss_info;
struct apple80211_facetime_wificalling_params;
struct apple80211_fastlane;
struct apple80211_feature_flags;
struct apple80211_firmware_csi_stats_t;
struct apple80211_frame_counters;
struct apple80211_fw_clock_info;
struct apple80211_fw_clock_source;
struct apple80211_fw_hot_channels;
struct apple80211_gas_query_t;
struct apple80211_guard_interval_data;
struct apple80211_he_capability;
struct apple80211_he_counters_ctl;
struct apple80211_host_clock_info;
struct apple80211_hp2p_ctrl;
struct apple80211_ht_capability;
struct apple80211_hw_mac_address;
struct apple80211_ie_data;
struct apple80211_infra_enumerated;
struct apple80211_infra_specific_stats;
struct apple80211_interface_availability;
struct apple80211_interface_setting;
struct apple80211_ipv4_params;
struct apple80211_ipv6_params;
struct apple80211_key;
struct apple80211_latency_all_ac;
struct apple80211_le_scan_params;
struct apple80211_leaky_ap_setting;
struct apple80211_leave_network;
struct apple80211_legacy_roam_profile_config;
struct apple80211_limited_aggregation_config;
struct apple80211_llw_params;
struct apple80211_lmtpc_config;
struct apple80211_lqm_config_t;
struct apple80211_lqm_statistics;
struct apple80211_lqm_summary;
struct apple80211_mcs_be_data;
struct apple80211_mcs_data;
struct apple80211_mcs_he_data;
struct apple80211_mcs_vht_data;
struct apple80211_mimo_config;
struct apple80211_mimo_status;
struct apple80211_mws_accessory_power_limit;
struct apple80211_mws_antenna_selection;
struct apple80211_mws_condition_id_config;
struct apple80211_mws_rfem_config;
struct apple80211_mws_scan_freq;
struct apple80211_mws_scan_freq_mode;
struct apple80211_mws_time_sharing;
struct apple80211_mws_wifi_channel_bitmap;
struct apple80211_ndd_data;
struct apple80211_network_data;
struct apple80211_noise_per_ant_t;
struct apple80211_nss_data;
struct apple80211_offload_arp_data;
struct apple80211_offload_ndp_data;
struct apple80211_offload_tcpka_enable_t;
struct apple80211_opmode_data;
struct apple80211_os_eligibility;
struct apple80211_p2p_coex_protection;
struct apple80211_p2p_device_capability;
struct apple80211_peer_cache_control;
struct apple80211_peer_cache_maximum_size;
struct apple80211_platform_config;
struct apple80211_pm_mode;
struct apple80211_pmk;
struct apple80211_power_budget_t;
struct apple80211_power_data;
struct apple80211_power_debug_info;
struct apple80211_power_profile;
struct apple80211_powersave_data;
struct apple80211_powertable_version_data;
struct apple80211_private_mac_data;
struct apple80211_ranging_authenticate_request_t;
struct apple80211_ranging_capabilities_t;
struct apple80211_ranging_enable_request_t;
struct apple80211_ranging_start_request_t;
struct apple80211_rate_data;
struct apple80211_rc2_bt_coex_param;
struct apple80211_reassoc;
struct apple80211_reset_command;
struct apple80211_roam_cache_data;
struct apple80211_roam_profile_all_bands;
struct apple80211_roam_profile_config;
struct apple80211_roam_sleep_history;
struct apple80211_rsdb_capability;
struct apple80211_rsn_xe_data;
struct apple80211_rssi_data;
struct apple80211_rtg_peer_stats_cfg;
struct apple80211_rx_data_stall_report;
struct apple80211_scan_data;
struct apple80211_sdb_enable;
struct apple80211_sensing_config_t;
struct apple80211_sensing_data_t;
struct apple80211_sensing_enable_t;
struct apple80211_sensing_info_t;
struct apple80211_set_property_unserialized_data;
struct apple80211_set_roam_lock;
struct apple80211_sib_coex_status;
struct apple80211_slow_wifi_feature_enabled;
struct apple80211_smartcca_opmode;
struct apple80211_ssid_data;
struct apple80211_standalone_state;
struct apple80211_stat_report;
struct apple80211_state_data;
struct apple80211_sup_channel_data;
struct apple80211_system_sleep_config;
struct apple80211_thermal_index_t;
struct apple80211_timestamping_en;
struct apple80211_timesync_gpio;
struct apple80211_timesync_info;
struct apple80211_timesync_rx_policy;
struct apple80211_timesync_stats;
struct apple80211_timesync_tx_policy;
struct apple80211_tko_dump;
struct apple80211_tko_params;
struct apple80211_tracker_interface_stats;
struct apple80211_tracker_stats;
struct apple80211_traffic_eng_params;
struct apple80211_trap_info_data;
struct apple80211_trap_mini_dump_data;
struct apple80211_tx_mode_config;
struct apple80211_tx_rate;
struct apple80211_txpower_data;
struct apple80211_txrx_chain_info;
struct apple80211_usb_host_notification_data;
struct apple80211_user_roam_cache;
struct apple80211_version_data;
struct apple80211_vht_capability;
struct apple80211_virt_if_create_data;
struct apple80211_virtual_if_state;
struct apple80211_voice_ind_state;
struct apple80211_wcl_abort_join;
struct apple80211_wcl_action_frame;
struct apple80211_wcl_advisory_info;
struct apple80211_wcl_arp_mode;
struct apple80211_wcl_low_latency_stats;
struct apple80211_wcl_qos_params;
struct apple80211_wcl_real_time_mode;
struct apple80211_wcl_traffic_counters;
struct apple80211_wcl_tx_rx_latency;
struct apple80211_wcl_ulofdma_state;
struct apple80211_wcl_update_link_state;
struct apple80211_wcl_wnm_config_t;
struct apple80211_wcl_wnm_offload_t;
struct apple80211_wow_low_power_mode;
struct apple80211_wow_test_data;
struct apple82011_postMessage_dps;
struct awdl_peer_advert_add;
struct bss_blacklist;
struct if_link_status;
struct ifdrv;
struct ifnet_traffic_descriptor_common;
struct ipsec_offload_policy;
struct ipsec_offload_sa;
struct mloAddrArray;
struct nicproxy_info_s;
struct packetCounters_t;
struct packet_info_tag;
struct peerSlotDataStats;
struct scanHomeAndAwayTime;
struct triggerCC;
struct userPrintCtx;

// Scoped nested types

class IO80211Controller;
class IOSkywalkInterface;
class IOSkywalkNetworkInterface;
class IOSkywalkEthernetInterface;
class IO80211SkywalkInterface;
class IO80211InfraInterface;
class IO80211InfraProtocol;
class IO80211VirtualInterface;
class IO80211AWDLProtocol;

// CoreCapture & IO80211WorkQueue helpers (exported C++ APIs in 26C62)
class CCPipe : public OSObject {
    OSDeclareAbstractStructors(CCPipe)
public:
    static CCPipe* withOwnerNameCapacity(IOService* owner, const char* ownerId, const char* name, const CCPipeOptions* opts);
};
extern "C" bool xnuCCPipeStartPipe(CCPipe* pipe) __asm__("__ZN6CCPipe9startPipeEv");

class CCStream : public OSObject {
    OSDeclareAbstractStructors(CCStream)
public:
    static CCStream* withPipeAndName(CCPipe* pipe, const char* name, const CCStreamOptions* opts);
};
class CCLogStream : public CCStream {};
class CCDataStream : public CCStream {};

class CCFaultReporter : public OSObject {
    OSDeclareAbstractStructors(CCFaultReporter)
public:
    static CCFaultReporter* withStreamWorkloop(CCDataStream* stream, IOWorkLoop* wl);
};

class IO80211FaultReporter : public OSObject {
    OSDeclareAbstractStructors(IO80211FaultReporter)
public:
    static IO80211FaultReporter* allocWithParams(CCFaultReporter* reporter);
};

class IO80211WorkQueue : public IOWorkLoop {
    OSDeclareAbstractStructors(IO80211WorkQueue)
public:
    static IO80211WorkQueue* workQueue();
};

// IOSkywalkFamily helper classes (exported C++ APIs in 26C62)
class IOSkywalkPacketQueue;
class IOSkywalkPacket : public OSObject {
    OSDeclareAbstractStructors(IOSkywalkPacket)
public:
    uint32_t getDataLength() const;
    uint32_t getBufferSize() const;
    uint32_t getPacketBufferCount() const;
    uint16_t getDataOffset() const;
    uint32_t getPacketType() const;
    void* getDataVirtualAddress() const;
    IOReturn prepareWithQueue(IOSkywalkPacketQueue* queue, uint32_t direction, uint32_t options);
    IOReturn setDataLength(uint32_t length);
    IOReturn setDataOffset(uint16_t offset);
    IOReturn setDataOffsetAndLength(uint16_t offset, uint32_t length);
};

class IOSkywalkNetworkPacket : public IOSkywalkPacket {
    OSDeclareAbstractStructors(IOSkywalkNetworkPacket)
public:
    IOReturn setHeadroom(uint8_t);
    IOReturn setLinkHeaderLength(uint8_t);
    IOReturn setIsLinkBroadcast(bool);
    IOReturn setIsLinkMulticast(bool);
    IOReturn setRxChecksumInfo(uint32_t, uint16_t);
};

class IOSkywalkPacketBufferPool : public OSObject {
    OSDeclareAbstractStructors(IOSkywalkPacketBufferPool)
public:
    struct PoolOptions {
        uint32_t packets0;
        uint32_t packets1;
        uint32_t bufferSize;
        uint32_t one;
        uint32_t zero;
        uint32_t flags;
        uint8_t  pad[0x30 - 6 * 4];
    };
    static IOSkywalkPacketBufferPool* withName(const char* name, OSObject* owner, uint32_t packetType, const PoolOptions* options);
    IOReturn allocatePacket(uint32_t type, IOSkywalkPacket** packet, uint32_t options);
    void deallocatePacket(IOSkywalkPacket* packet);
};

class IOSkywalkPacketQueue : public IOEventSource {
    OSDeclareAbstractStructors(IOSkywalkPacketQueue)
public:
    uint32_t getQueueId() const;
    uint32_t getCapacity() const;
    uint32_t getFreeSpace() const;
    bool isQueueReady() const;
    IOReturn synchronize(uint32_t options);
};

class IOSkywalkTxSubmissionQueue : public IOSkywalkPacketQueue {
    OSDeclareAbstractStructors(IOSkywalkTxSubmissionQueue)
public:
    typedef uint32_t (*DequeueAction)(OSObject*, IOSkywalkTxSubmissionQueue*, IOSkywalkPacket* const*, uint32_t, void*);
    IOReturn requestDequeue(void* context, uint32_t options);
    static IOSkywalkTxSubmissionQueue* withPool(
        IOSkywalkPacketBufferPool* pool, uint32_t capacity, uint32_t queueId,
        OSObject* target, DequeueAction dequeueAction, void* refcon, uint32_t options);
};

class IOSkywalkTxCompletionQueue : public IOSkywalkPacketQueue {
    OSDeclareAbstractStructors(IOSkywalkTxCompletionQueue)
public:
    typedef uint32_t (*EnqueueAction)(OSObject*, IOSkywalkTxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*);
    IOReturn enqueuePackets(IOSkywalkPacket* const* packets, uint32_t count, uint32_t options);
    static IOSkywalkTxCompletionQueue* withPool(
        IOSkywalkPacketBufferPool* pool, uint32_t capacity, uint32_t queueId,
        OSObject* target, EnqueueAction action, void* refcon, uint32_t options);
};

class IOSkywalkRxSubmissionQueue : public IOSkywalkPacketQueue {
    OSDeclareAbstractStructors(IOSkywalkRxSubmissionQueue)
public:
    typedef uint32_t (*DequeueAction)(OSObject*, IOSkywalkRxSubmissionQueue*, IOSkywalkPacket* const*, uint32_t, void*);
    static IOSkywalkRxSubmissionQueue* withPool(
        IOSkywalkPacketBufferPool* pool, uint32_t capacity, uint32_t queueId, uint32_t serviceClass,
        OSObject* target, DequeueAction action, void* refcon, uint32_t options);
};

class IOSkywalkRxCompletionQueue : public IOSkywalkPacketQueue {
    OSDeclareAbstractStructors(IOSkywalkRxCompletionQueue)
public:
    typedef uint32_t (*EnqueueAction)(OSObject*, IOSkywalkRxCompletionQueue*, IOSkywalkPacket**, uint32_t, void*);
    IOReturn enqueuePackets(IOSkywalkPacket* const* packets, uint32_t count, uint32_t options);
    static IOSkywalkRxCompletionQueue* withPool(
        IOSkywalkPacketBufferPool* pool, uint32_t capacity, uint32_t queueId,
        OSObject* target, EnqueueAction action, void* refcon, uint32_t options);
};

class IO80211BufferPool;
class IO80211Buffer : public OSObject {
    OSDeclareAbstractStructors(IO80211Buffer)
public:
    static IO80211Buffer* allocBuffer(IO80211BufferOptions* options);
    static IO80211Buffer* allocBufferSingle(uint32_t a, size_t len, IO80211BufferPool** pool, const char* tag);
    void* getBytesNoCopy();
    void* getBytesNoCopy(size_t offset, size_t length);
    IOReturn writeBytes(size_t offset, const void* bytes, size_t length);
    IOReturn setLength(size_t length);
    void returnBuffer();
};

class IO80211BufferPool : public OSObject {
    OSDeclareAbstractStructors(IO80211BufferPool)
public:
    IO80211Buffer* getBuffer();
    void returnBuffer(IO80211Buffer* buf);
};

class IO80211DynamicBufferPool : public IO80211BufferPool {
    OSDeclareAbstractStructors(IO80211DynamicBufferPool)
public:
    static IO80211DynamicBufferPool* withOptions(IO80211BufferPoolOptions* opts);
    IO80211Buffer* getBuffer();
    void returnBuffer(IO80211Buffer* buf);
};

class IO80211PeerManager : public OSObject {
    OSDeclareAbstractStructors(IO80211PeerManager)
public:
    void setLastUnicastRxLinkActivity(uint64_t ts);
    void setLastUnicastTxLinkActivity(uint64_t ts);
};

class IO80211Controller : public IOEthernetController {
    OSDeclareAbstractStructors(IO80211Controller)
public:
    IO80211VirtualInterface* getAwdlInterface();
    void setAwdlInterface(IO80211VirtualInterface* iface);
    IOReturn postMessage(IO80211SkywalkInterface* iface, uint32_t msg, void* data, size_t dataLen, bool sync);
    virtual void free() override; // slot 22 div=0xedc5
    virtual bool init(OSDictionary*) override; // slot 77 div=0x43aa
    virtual IOReturn configureReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 137 div=0xb049
    virtual IOReturn updateReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 138 div=0xc4b2
    virtual bool start(IOService*) override; // slot 190 div=0x3c68
    virtual void stop(IOService*) override; // slot 191 div=0xb085
    virtual IOWorkLoop* getWorkLoop() const override; // slot 215 div=0x638e
    virtual const char* stringFromReturn(int) override; // slot 246 div=0x37ce
    virtual int errnoFromReturn(int) override; // slot 247 div=0xa4c7
    virtual UInt32 getFeatures() const override; // slot 274 div=0xe6e8
    virtual const OSString* newVendorString() const override; // slot 275 div=0xea52
    virtual const OSString* newModelString() const override; // slot 276 div=0x39f4
    virtual bool createWorkLoop() override; // slot 312 div=0xa0b5
    virtual IOReturn getHardwareAddress(IOEthernetAddress*) override; // slot 362 div=0xe6df
    virtual IOReturn setMulticastMode(bool) override; // slot 364 div=0xc8ed
    virtual IOReturn setPromiscuousMode(bool) override; // slot 366 div=0x7a53
    virtual IOReturn isCommandProhibited(int) = 0; // slot 400 div=0x2905
    virtual bool createWorkQueue(); // slot 401 div=0x6f3e
    virtual IOReturn debugStateInit(); // slot 402 div=0x4605
    virtual IO80211WorkQueue* getWorkQueue() const; // slot 403 div=0xb811
    virtual IOReturn requestPacketTx(void*, unsigned int); // slot 404 div=0x1d43
    virtual IOCommandGate* getIO80211CommandGate() const; // slot 405 div=0x6353
    virtual IO80211SkywalkInterface* getPrimarySkywalkInterface(); // slot 406 div=0x063d
    virtual IOReturn bpfOutputPacket(OSObject*, unsigned int, __mbuf*); // slot 407 div=0xbd2f
    virtual IOReturn monitorModeSetEnabled(bool, unsigned int); // slot 408 div=0x3b81
    virtual IOReturn handleCardSpecific(IO80211SkywalkInterface*, unsigned long, void*, bool) = 0; // slot 409 div=0x7856
    virtual UInt32 hardwareOutputQueueDepth(); // slot 410 div=0x68ae
    virtual IOReturn performCountryCodeOperation(IO80211CountryCodeOp); // slot 411 div=0xb438
    virtual IOReturn dataLinkLayerAttachComplete(); // slot 412 div=0x5b58
    virtual IOReturn enableFeature(IO80211FeatureCode, void*); // slot 413 div=0x5f1f
    virtual IOReturn getDRIVER_VERSION(IO80211SkywalkInterface*, apple80211_version_data*) = 0; // slot 414 div=0x6d12
    virtual IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface*, apple80211_version_data*) = 0; // slot 415 div=0x7eb9
    virtual IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface*, apple80211_capability_data*) = 0; // slot 416 div=0x0b81
    virtual IOReturn getPOWER(IO80211SkywalkInterface*, apple80211_power_data*) = 0; // slot 417 div=0x892d
    virtual IOReturn setPOWER(IO80211SkywalkInterface*, apple80211_power_data*) = 0; // slot 418 div=0x7ee5
    virtual IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface*, apple80211_country_code_data*) = 0; // slot 419 div=0x8ceb
    virtual IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface*, apple80211_country_code_data*) = 0; // slot 420 div=0x88ac
    virtual IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface*, apple80211_debug_command*) = 0; // slot 421 div=0x4c4f
    virtual IOReturn getPLATFORM_CONFIG(IO80211SkywalkInterface*, apple80211_platform_config*); // slot 422 div=0xf57b
    virtual IOReturn enableVirtualInterface(IO80211VirtualInterface*); // slot 423 div=0x91b5
    virtual IOReturn disableVirtualInterface(IO80211VirtualInterface*); // slot 424 div=0x85d8
    virtual bool requiresExplicitMBufRelease(); // slot 425 div=0xbd58
    virtual bool flowIdSupported(); // slot 426 div=0xf700
    virtual IOReturn requestFlowQueue(FlowIdMetadata const*); // slot 427 div=0xe0f1
    virtual IOReturn releaseFlowQueue(IO80211FlowQueue*); // slot 428 div=0x8093
    virtual IOReturn getLogPipes(CCPipe**, CCPipe**, CCPipe**); // slot 429 div=0x3339
    virtual CCLogStream* getLogger() const = 0; // slot 430 div=0x6dc2
    virtual IOReturn enableFeatureForLoggingFlags(unsigned long long); // slot 431 div=0x6112
    virtual IOReturn requestQueueSizeAndTimeout(unsigned short*, unsigned short*); // slot 432 div=0x2dc8
    virtual IOReturn enablePacketTimestamping(); // slot 433 div=0x6b91
    virtual IOReturn disablePacketTimestamping(); // slot 434 div=0x80ac
    virtual UInt64 getPacketTSCounter(); // slot 435 div=0xbda8
    virtual CCDataStream* getDriverTextLog(); // slot 436 div=0xf6a6
    virtual IOReturn selfDiagnosticsReport(int, char const*, unsigned int); // slot 437 div=0x6002
    virtual IO80211FaultReporter* getFaultReporterFromDriver() = 0; // slot 438 div=0x2eb9
    virtual IOReturn allocIO80211RecursiveLock(); // slot 439 div=0xafa2
    virtual UInt32 getDataQueueDepth(OSObject*); // slot 440 div=0x7176
    virtual bool wasDynSARInFailSafeMode(); // slot 441 div=0xa511
    virtual IOReturn updateAdvisoryScoresIfNeed(); // slot 442 div=0xe42b
    virtual IOReturn getAVCAdvisoryInfo(IO80211InterfaceAVCAdvisory*); // slot 443 div=0x89be
    virtual UInt32 getActionFramePoolCapacity(); // slot 444 div=0xf4a5
    virtual IO80211PostOffice* getPostOffice(); // slot 445 div=0xe439
    virtual IOReturn CreatePostOffice(); // slot 446 div=0x9491
    virtual bool attachInterface(OSObject*, IOService*); // slot 447 div=0x6ae3
    virtual void detachInterface(OSObject*, bool); // slot 448 div=0xc96f
    virtual IO80211VirtualInterface* createVirtualInterface(ether_addr*, unsigned int); // slot 449 div=0xd3d5
    virtual bool attachVirtualInterface(IO80211VirtualInterface**, ether_addr*, unsigned int, bool); // slot 450 div=0x6e17
    virtual void detachVirtualInterface(IO80211VirtualInterface*, bool); // slot 451 div=0xf40c
    virtual IOReturn _RESERVEDIO80211Controller0(); // slot 452 div=0x2c8f
    virtual IOReturn _RESERVEDIO80211Controller1(); // slot 453 div=0xfb97
    virtual IOReturn _RESERVEDIO80211Controller2(); // slot 454 div=0xe113
    virtual IOReturn _RESERVEDIO80211Controller3(); // slot 455 div=0x0b22
    virtual IOReturn _RESERVEDIO80211Controller4(); // slot 456 div=0xffe2
    virtual IOReturn _RESERVEDIO80211Controller5(); // slot 457 div=0xf585
    virtual IOReturn _RESERVEDIO80211Controller6(); // slot 458 div=0xe347
    virtual IOReturn _RESERVEDIO80211Controller7(); // slot 459 div=0x4872
    virtual IOReturn _RESERVEDIO80211Controller8(); // slot 460 div=0xf72c
    virtual IOReturn _RESERVEDIO80211Controller9(); // slot 461 div=0xa638
    virtual IOReturn _RESERVEDIO80211Controller10(); // slot 462 div=0xc3b0
    virtual IOReturn _RESERVEDIO80211Controller11(); // slot 463 div=0x1ced
    virtual IOReturn _RESERVEDIO80211Controller12(); // slot 464 div=0xfe2e
    virtual IOReturn _RESERVEDIO80211Controller13(); // slot 465 div=0xefeb
    virtual IOReturn _RESERVEDIO80211Controller14(); // slot 466 div=0x4fb9
    virtual IOReturn _RESERVEDIO80211Controller15(); // slot 467 div=0x4001
    virtual IOReturn setMulticastList(ether_addr const*, unsigned int); // slot 468 div=0xb6d8
    virtual IOReturn getTotalRxUnicastFrames(apple80211_tracker_stats&); // slot 469 div=0xc655
    virtual bool reportsPerInterfacePeerCacheLimits(); // slot 470 div=0x3a85
protected:
    uint8_t _pad_IO80211Controller[0x128 - 0x118];
};
static_assert(sizeof(IO80211Controller) == 0x128, "IO80211Controller size must match 26C62 arm64e");

class IOSkywalkInterface : public IOService {
    OSDeclareAbstractStructors(IOSkywalkInterface)
public:
    virtual void free() override; // slot 22 div=0xedc5
    virtual bool init(OSDictionary*) override; // slot 77 div=0x43aa
    virtual bool willTerminate(IOService*, unsigned int) override; // slot 132 div=0xa51b
    virtual bool didTerminate(IOService*, unsigned int, bool*) override; // slot 133 div=0x4577
    virtual bool handleOpen(IOService*, unsigned int, void*) override; // slot 195 div=0x55eb
    virtual void handleClose(IOService*, unsigned int) override; // slot 196 div=0xe933
    virtual bool handleIsOpen(IOService const*) const override; // slot 197 div=0xaec3
    virtual IOReturn enable(unsigned int) = 0; // slot 272 div=0xa4ed
    virtual IOReturn disable(unsigned int) = 0; // slot 273 div=0xf2f6
    virtual IOReturn clientConnectWithTask(task*, IOService*, unsigned int); // slot 274 div=0xd9f0
    virtual IOReturn clientDisconnect(IOService*, unsigned int); // slot 275 div=0xabcb
    virtual IOReturn isTerminating(); // slot 276 div=0x3368
    virtual IOReturn _RESERVEDIOSkywalkInterface0(); // slot 277 div=0xf945
    virtual IOReturn _RESERVEDIOSkywalkInterface1(); // slot 278 div=0x9b00
    virtual IOReturn _RESERVEDIOSkywalkInterface2(); // slot 279 div=0x4c3b
    virtual IOReturn _RESERVEDIOSkywalkInterface3(); // slot 280 div=0xab66
    virtual IOReturn _RESERVEDIOSkywalkInterface4(); // slot 281 div=0xef84
    virtual IOReturn _RESERVEDIOSkywalkInterface5(); // slot 282 div=0x78b7
    virtual IOReturn _RESERVEDIOSkywalkInterface6(); // slot 283 div=0xcd48
    virtual IOReturn _RESERVEDIOSkywalkInterface7(); // slot 284 div=0xd732
    virtual IOReturn _RESERVEDIOSkywalkInterface8(); // slot 285 div=0xb32e
    virtual IOReturn _RESERVEDIOSkywalkInterface9(); // slot 286 div=0x515c
    virtual IOReturn _RESERVEDIOSkywalkInterface10(); // slot 287 div=0xe6bd
protected:
    uint8_t _pad_IOSkywalkInterface[0xb0 - 0x88];
};
static_assert(sizeof(IOSkywalkInterface) == 0xb0, "IOSkywalkInterface size must match 26C62 arm64e");

class IOSkywalkNetworkInterface : public IOSkywalkInterface {
    OSDeclareAbstractStructors(IOSkywalkNetworkInterface)
public:
    struct IOSkywalkTSOOptions;
    struct RegistrationInfo { uint8_t _raw[0x100]; };
    IOReturn reportLinkQuality(uint32_t quality);
    virtual void free() override; // slot 22 div=0xedc5
    virtual bool init(OSDictionary*) override; // slot 77 div=0x43aa
    virtual bool willTerminate(IOService*, unsigned int) override; // slot 132 div=0xa51b
    virtual void stop(IOService*) override; // slot 191 div=0xb085
    virtual void joinPMtree(IOService*) override; // slot 250 div=0x4bc0
    virtual IOReturn setAggressiveness(unsigned long, unsigned long) override; // slot 254 div=0xea1b
    virtual IOReturn enable(unsigned int) override; // slot 272 div=0xa4ed
    virtual IOReturn disable(unsigned int) override; // slot 273 div=0xf2f6
    virtual IOReturn registerNetworkInterfaceWithLogicalLink(IOSkywalkNetworkInterface::RegistrationInfo const*, IOSkywalkLogicalLink*, IOSkywalkPacketBufferPool*, IOSkywalkPacketBufferPool*, unsigned int); // slot 288 div=0x160d
    virtual IOReturn deregisterLogicalLink(); // slot 289 div=0x6a1e
    virtual bool initBSDInterfaceParameters(ifnet_init_eparams*, sockaddr_dl**) = 0; // slot 290 div=0xb632
    virtual bool prepareBSDInterface(__ifnet*, unsigned int); // slot 291 div=0xfd33
    virtual IOReturn finalizeBSDInterface(__ifnet*, unsigned int); // slot 292 div=0xaaa5
    virtual IOReturn getBSDInterface() const; // slot 293 div=0xe8e7
    virtual IOReturn setBSDName(char const*); // slot 294 div=0x17f7
    virtual const char* getBSDName() const; // slot 295 div=0x213a
    virtual IOReturn processBSDCommand(__ifnet*, unsigned int, void*); // slot 296 div=0x70a2
    virtual IOReturn processInterfaceCommand(ifdrv*); // slot 297 div=0x0014
    virtual IOReturn interfaceAdvisoryEnable(bool); // slot 298 div=0x8144
    virtual IOReturn setRxFlowSteering(unsigned int, ifnet_traffic_descriptor_common*, unsigned int); // slot 299 div=0x3762
    virtual void setInterfaceEnable(bool); // slot 300 div=0xe672
    virtual IOReturn setRunningState(bool); // slot 301 div=0x7acc
    virtual IOReturn handleChosenMedia(unsigned int); // slot 302 div=0x4725
    virtual IOReturn getSupportedMediaArray(unsigned int*, unsigned int*); // slot 303 div=0x7201
    virtual IOReturn getPacketTapInfo(unsigned int*, unsigned int*); // slot 304 div=0x04cd
    virtual IOReturn getUnsentDataByteCount(unsigned int*, unsigned int*, unsigned int) const; // slot 305 div=0x6bc7
    virtual IOReturn getSupportedWakeFlags(unsigned int*); // slot 306 div=0xb682
    virtual IOReturn enableNetworkWake(unsigned int); // slot 307 div=0x4e8e
    virtual IOReturn calculateRingSizeForQueue(IOSkywalkPacketQueue const*, unsigned int*) const; // slot 308 div=0x85e6
    virtual UInt32 getMaxTransferUnit(); // slot 309 div=0x179b
    virtual IOReturn setMaxTransferUnit(unsigned int); // slot 310 div=0xe553
    virtual UInt32 getMinPacketSize(); // slot 311 div=0x2289
    virtual uint32_t getHardwareAssists(); // slot 312 div=0xc8ff
    virtual IOReturn setHardwareAssists(unsigned int, unsigned int); // slot 313 div=0xd82d
    virtual UInt32 getInterfaceFamily(); // slot 314 div=0xad0a
    virtual UInt32 getInterfaceSubFamily(); // slot 315 div=0x1c46
    virtual UInt32 getInitialMedia(); // slot 316 div=0xa801
    virtual IOReturn getFeatureFlags(); // slot 317 div=0x06f2
    virtual IOReturn getTxDataOffset(); // slot 318 div=0x2d5d
    virtual IOReturn captureInterfaceState(unsigned int); // slot 319 div=0xb035
    virtual IOReturn restoreInterfaceState(unsigned int); // slot 320 div=0x2dcf
    virtual IOReturn setMTU(unsigned int); // slot 321 div=0xd2f6
    virtual IOReturn bpfTap(unsigned int, unsigned int); // slot 322 div=0xe8f3
    virtual const char* getBSDNamePrefix(); // slot 323 div=0xb41d
    virtual IOReturn getBSDUnitNumber(); // slot 324 div=0xcbb9
    virtual IOReturn classNameOverride(); // slot 325 div=0xd9aa
    virtual IOReturn deferBSDAttach(bool); // slot 326 div=0x7670
    virtual IOReturn reportDetailedLinkStatus(if_link_status const*); // slot 327 div=0x705b
    virtual IOReturn getTSOOptions(IOSkywalkNetworkInterface::IOSkywalkTSOOptions*); // slot 328 div=0x2095
    virtual IOReturn ipsecOffloadSAAdd(ipsec_offload_sa*, unsigned long long*); // slot 329 div=0x16a7
    virtual IOReturn ipsecOffloadSADelete(unsigned long long); // slot 330 div=0x3757
    virtual IOReturn ipsecOffloadSAAdvanceESN(unsigned long long, unsigned long long); // slot 331 div=0x3571
    virtual IOReturn ipsecOffloadPolicyAdd(ipsec_offload_policy*, unsigned long long*); // slot 332 div=0xe0b9
    virtual IOReturn ipsecOffloadPolicyDelete(unsigned long long); // slot 333 div=0xebbf
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface0(); // slot 334 div=0xf176
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface1(); // slot 335 div=0xb651
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface2(); // slot 336 div=0x22da
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface3(); // slot 337 div=0x5ca4
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface4(); // slot 338 div=0xac47
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface5(); // slot 339 div=0xdcf8
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface6(); // slot 340 div=0x02c1
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface7(); // slot 341 div=0x3228
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface8(); // slot 342 div=0xe571
    virtual IOReturn _RESERVEDIOSkywalkNetworkInterface9(); // slot 343 div=0x1d1e
protected:
    uint8_t _pad_IOSkywalkNetworkInterface[0xe0 - 0xb0];
};
static_assert(sizeof(IOSkywalkNetworkInterface) == 0xe0, "IOSkywalkNetworkInterface size must match 26C62 arm64e");

class IOSkywalkEthernetInterface : public IOSkywalkNetworkInterface {
    OSDeclareAbstractStructors(IOSkywalkEthernetInterface)
public:
    struct RegistrationInfo { uint8_t _raw[0x130]; };
    bool initRegistrationInfo(RegistrationInfo* info, uint32_t version, size_t size);
    IOReturn registerEthernetInterface(const RegistrationInfo* info, IOSkywalkPacketQueue** queues, uint32_t queueCount, IOSkywalkPacketBufferPool* txPool, IOSkywalkPacketBufferPool* rxPool, uint32_t flags);
    IOReturn deregisterEthernetInterface(uint32_t flags);
    virtual void free() override; // slot 22 div=0xedc5
    virtual bool init(OSDictionary*) override; // slot 77 div=0x43aa
    virtual IOReturn newUserClient(task*, void*, unsigned int, OSDictionary*, IOUserClient**) override; // slot 244 div=0x82cd
    virtual IOReturn setPowerState(unsigned long, IOService*) override; // slot 259 div=0x699e
    virtual IOReturn enable(unsigned int) override; // slot 272 div=0xa4ed
    virtual bool initBSDInterfaceParameters(ifnet_init_eparams*, sockaddr_dl**) override; // slot 290 div=0xb632
    virtual bool prepareBSDInterface(__ifnet*, unsigned int) override; // slot 291 div=0xfd33
    virtual IOReturn processBSDCommand(__ifnet*, unsigned int, void*) override; // slot 296 div=0x70a2
    virtual IOReturn getPacketTapInfo(unsigned int*, unsigned int*) override; // slot 304 div=0x04cd
    virtual IOReturn enableNetworkWake(unsigned int) override; // slot 307 div=0x4e8e
    virtual UInt32 getMaxTransferUnit() override; // slot 309 div=0x179b
    virtual UInt32 getMinPacketSize() override; // slot 311 div=0x2289
    virtual UInt32 getInterfaceFamily() override; // slot 314 div=0xad0a
    virtual UInt32 getInterfaceSubFamily() override; // slot 315 div=0x1c46
    virtual UInt32 getInitialMedia() override; // slot 316 div=0xa801
    virtual const char* getBSDNamePrefix() override; // slot 323 div=0xb41d
    virtual IOReturn getHardwareAddress(ether_addr*); // slot 344 div=0x878f
    virtual IOReturn setHardwareAddress(ether_addr*); // slot 345 div=0x9382
    virtual IOReturn setLinkLayerAddress(ether_addr*); // slot 346 div=0x35f1
    virtual IOReturn configureMulticastFilter(unsigned int, ether_addr const*, unsigned int); // slot 347 div=0xea0a
    virtual IOReturn setMulticastAddresses(ether_addr const*, unsigned int); // slot 348 div=0xf6b1
    virtual IOReturn setAllMulticastModeEnable(bool); // slot 349 div=0xb0e4
    virtual IOReturn setPromiscuousModeEnable(bool, unsigned int); // slot 350 div=0x693f
    virtual IOReturn reportNicProxyLimits(nicproxy_limits_info_s); // slot 351 div=0x61c3
    virtual IOReturn hwConfigNicProxyData(nicproxy_info_s*); // slot 352 div=0x4c7a
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface0(); // slot 353 div=0xb72d
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface1(); // slot 354 div=0xe6c1
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface2(); // slot 355 div=0xe22f
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface3(); // slot 356 div=0xaa8f
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface4(); // slot 357 div=0x3b06
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface5(); // slot 358 div=0x3c3c
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface6(); // slot 359 div=0xff47
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface7(); // slot 360 div=0x417d
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface8(); // slot 361 div=0x78d2
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface9(); // slot 362 div=0x8a29
    virtual IOReturn _RESERVEDIOSkywalkEthernetInterface10(); // slot 363 div=0xb29c
protected:
    uint8_t _pad_IOSkywalkEthernetInterface[0x120 - 0xe0];
};
static_assert(sizeof(IOSkywalkEthernetInterface) == 0x120, "IOSkywalkEthernetInterface size must match 26C62 arm64e");

class IO80211SkywalkInterface : public IOSkywalkEthernetInterface {
    OSDeclareAbstractStructors(IO80211SkywalkInterface)
public:
    IO80211PeerManager* getPeerManager();
    IO80211WorkQueue* getWorkQueue();
    void setInterfaceId(uint32_t id);
    void setInterfaceRole(uint32_t role);
    virtual bool init() override; // slot 21 div=0x4a6a
    virtual void free() override; // slot 22 div=0xedc5
    virtual IOReturn configureReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 137 div=0xb049
    virtual IOReturn updateReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 138 div=0xc4b2
    virtual bool start(IOService*) override; // slot 190 div=0x3c68
    virtual void stop(IOService*) override; // slot 191 div=0xb085
    virtual IOReturn newUserClient(task*, void*, unsigned int, OSDictionary*, IOUserClient**) override; // slot 244 div=0x82cd
    virtual const char* stringFromReturn(int) override; // slot 246 div=0x37ce
    virtual int errnoFromReturn(int) override; // slot 247 div=0xa4c7
    virtual IOReturn setPowerState(unsigned long, IOService*) override; // slot 259 div=0x699e
    virtual unsigned long maxCapabilityForDomainState(unsigned long) override; // slot 260 div=0x2b52
    virtual unsigned long initialPowerStateForDomainState(unsigned long) override; // slot 261 div=0xf40e
    virtual IOReturn enable(unsigned int) override; // slot 272 div=0xa4ed
    virtual IOReturn disable(unsigned int) override; // slot 273 div=0xf2f6
    virtual bool initBSDInterfaceParameters(ifnet_init_eparams*, sockaddr_dl**) override; // slot 290 div=0xb632
    virtual bool prepareBSDInterface(__ifnet*, unsigned int) override; // slot 291 div=0xfd33
    virtual IOReturn processBSDCommand(__ifnet*, unsigned int, void*) override; // slot 296 div=0x70a2
    virtual void setInterfaceEnable(bool) override; // slot 300 div=0xe672
    virtual IOReturn setRunningState(bool) override; // slot 301 div=0x7acc
    virtual IOReturn handleChosenMedia(unsigned int) override; // slot 302 div=0x4725
    virtual IOReturn getSupportedMediaArray(unsigned int*, unsigned int*) override; // slot 303 div=0x7201
    virtual IOReturn getFeatureFlags() override; // slot 317 div=0x06f2
    virtual IOReturn classNameOverride() override; // slot 325 div=0xd9aa
    virtual IOReturn getHardwareAddress(ether_addr*) override; // slot 344 div=0x878f
    virtual IOReturn setHardwareAddress(ether_addr*) override; // slot 345 div=0x9382
    virtual IOReturn setPromiscuousModeEnable(bool, unsigned int) override; // slot 350 div=0x693f
    virtual IO80211PeerManager* createPeerManager(); // slot 364 div=0x851f
    virtual IOReturn createPeer(unsigned char const*, IO80211PeerManager*); // slot 365 div=0x98fc
    virtual IOReturn postMessage(unsigned int, void*, unsigned long, bool); // slot 366 div=0xc1a0
    virtual IOReturn postMessageOutOfOrder(unsigned int, void*, unsigned long, bool); // slot 367 div=0xd97f
    virtual IOReturn reportDataPathEvents(unsigned int, void*, unsigned long, bool); // slot 368 div=0xf6bf
    virtual IOReturn recordOutputPackets(TxSubmissionDequeueStats*, TxSubmissionDequeueStats*); // slot 369 div=0x1bda
    virtual IOReturn recordOutputPacket(apple80211_wme_ac, int, int); // slot 370 div=0x4224
    virtual IOReturn logTxPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, apple80211_wme_ac, bool); // slot 371 div=0x7200
    virtual IOReturn logTxCompletionPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, unsigned char*, apple80211_wme_ac, int, unsigned int, bool, bool); // slot 372 div=0xbe51
    virtual IOReturn recordCompletionPackets(TxCompletionEnqueueStats*, TxCompletionEnqueueStats*); // slot 373 div=0xc91a
    virtual IOReturn inputPacket(IO80211NetworkPacket*, packet_info_tag*, ether_header*, bool*, bool); // slot 374 div=0x165a
    virtual IOReturn forwardInfraRelayPackets(IO80211NetworkPacket*, ether_header*); // slot 375 div=0x3a41
    virtual IOReturn logSkywalkTxReqPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, unsigned char*, apple80211_wme_ac, bool); // slot 376 div=0x55df
    virtual IOReturn pendingPackets(unsigned char); // slot 377 div=0x6a50
    virtual IOReturn packetSpace(unsigned char); // slot 378 div=0xa7c3
    virtual IOReturn isChipInterfaceReady(); // slot 379 div=0x8ad6
    virtual IOReturn isDebounceOnGoing(); // slot 380 div=0x5531
    virtual UInt32 linkState(); // slot 381 div=0x22ef
    virtual IOReturn setScanningState(unsigned int, bool, apple80211_scan_data*, int); // slot 382 div=0xf674
    virtual IOReturn setDataPathState(bool); // slot 383 div=0x0881
    virtual IOReturn getScanManager(); // slot 384 div=0x0dfa
    virtual IO80211Controller* getController(); // slot 385 div=0x96bd
    virtual IOReturn updateLinkParameters(apple80211_interface_availability*); // slot 386 div=0x7155
    virtual IOReturn updateInterfaceCoexRiskPct(unsigned long long); // slot 387 div=0x8ad7
    virtual IOReturn setLQM(unsigned long long); // slot 388 div=0xd6e0
    virtual IOReturn updateLinkStatus(); // slot 389 div=0x1119
    virtual IOReturn updateLinkStatusGated(); // slot 390 div=0x86eb
    virtual IOReturn setInterfaceExtendedCCA(apple80211_channel, apple80211_cca_report*); // slot 391 div=0xa24d
    virtual IOReturn setInterfaceCCA(apple80211_channel, int); // slot 392 div=0x9a4d
    virtual IOReturn setInterfaceNF(apple80211_channel, long long); // slot 393 div=0x526e
    virtual IOReturn setInterfaceOFDMDesense(apple80211_channel, long long); // slot 394 div=0x92a0
    virtual IOReturn removePacketQueue(IO80211FlowQueueHash*); // slot 395 div=0x8d7e
    virtual IOReturn setDebugFlags(unsigned long long, unsigned int); // slot 396 div=0xcc45
    virtual IOReturn debugFlags(); // slot 397 div=0xcb86
    virtual IOReturn setInterfaceChipCounters(apple80211_stat_report*, apple80211_chip_counters_tx*, apple80211_chip_error_counters_tx*, apple80211_chip_counters_rx*); // slot 398 div=0xda00
    virtual IOReturn setInterfaceMIBdot11(apple80211_stat_report*, apple80211_ManagementInformationBasedot11_counters*); // slot 399 div=0x7c33
    virtual IOReturn setFrameStats(apple80211_stat_report*, apple80211_frame_counters*); // slot 400 div=0xcdb6
    virtual IOReturn setInfraSpecificFrameStats(apple80211_stat_report*, apple80211_infra_specific_stats*); // slot 401 div=0xec9a
    virtual IOReturn setRxDataStallStats(apple80211_stat_report*, apple80211_rx_data_stall_report*); // slot 402 div=0x9200
    virtual IOReturn getWmeTxCounters(unsigned long long*); // slot 403 div=0x959c
    virtual IOReturn setPeerManagerLogFlag(unsigned int, unsigned int, unsigned int); // slot 404 div=0xe9f5
    virtual IOReturn setWoWEnabled(bool); // slot 405 div=0x57da
    virtual bool wowEnabled(); // slot 406 div=0xe05c
    virtual IOReturn printDataPath(userPrintCtx*); // slot 407 div=0xea24
    virtual UInt32 getDataQueueDepth(); // slot 408 div=0x337e
    virtual IOReturn findOrCreateFlowQueue(IO80211FlowQueueHash); // slot 409 div=0xe9da
    virtual IOReturn findOrCreateFlowQueueWithCache(IO80211FlowQueueHash, bool*); // slot 410 div=0xb674
    virtual IOReturn findExistingFlowQueue(IO80211FlowQueueHash); // slot 411 div=0xa549
    virtual IOReturn removePacketQueue(IO80211FlowQueueHash const*); // slot 412 div=0x5eb8
    virtual IOReturn flushPacketQueues(); // slot 413 div=0x6719
    virtual IOReturn cachePeer(ether_addr*, unsigned int*); // slot 414 div=0xefb0
    virtual IOReturn shouldLog(unsigned long long); // slot 415 div=0x4560
    virtual IOReturn vlogDebug(unsigned long long, char const*, char*); // slot 416 div=0x76c1
    virtual IOReturn vlogDebugBPF(unsigned long long, char const*, char*); // slot 417 div=0x4fcb
    virtual IOReturn createLinkQualityMonitor(IO80211Peer*, bool); // slot 418 div=0x79db
    virtual IOReturn releaseLinkQualityMonitor(IO80211Peer*); // slot 419 div=0x5f26
    virtual IO80211P2PSkywalkPeerManager* getP2PSkywalkPeerMgr(); // slot 420 div=0xb86b
    virtual IOReturn isCommandProhibited(int); // slot 421 div=0x8dd9
    virtual IOReturn findPeer(ether_addr&); // slot 422 div=0x5ba0
    virtual IOReturn setNotificationProperty(OSSymbol const*, OSObject const*); // slot 423 div=0x407f
    virtual IOReturn getWorkerMatchingDict(OSString*); // slot 424 div=0x4854
    virtual bool init(IOService*, ether_addr*); // slot 425 div=0xbbb5
    virtual bool isInterfaceEnabled(); // slot 426 div=0xcf07
    virtual ether_addr* getSelfMacAddr(); // slot 427 div=0x7af7
    virtual IOReturn getPacketPool(OSString*); // slot 428 div=0xc109
    virtual CCLogStream* getLogger() const; // slot 429 div=0x2c9b
    virtual IOReturn handleSIOCSIFADDR(); // slot 430 div=0xdc68
    virtual IOReturn debugHandler(apple80211_debug_command*); // slot 431 div=0x43d8
    virtual IOReturn statsDump(); // slot 432 div=0x817f
    virtual IOReturn powerOnNotification(); // slot 433 div=0x532c
    virtual IOReturn powerOffNotification(); // slot 434 div=0xc3f3
    virtual IOReturn getTxQueueDepth(); // slot 435 div=0x9d51
    virtual UInt32 getRxQueueCapacity(); // slot 436 div=0xfdf8
    virtual IOReturn updateRxCounter(unsigned long long); // slot 437 div=0xb33b
    virtual IOReturn getMultiCastQueue(); // slot 438 div=0xb890
    virtual IOReturn getAssocState(); // slot 439 div=0xf45b
    virtual IOReturn notifyQueueState(apple80211_wme_ac, unsigned short); // slot 440 div=0x8602
    virtual IOReturn getTxHeadroom(); // slot 441 div=0x1352
    virtual IOSkywalkRxCompletionQueue* getRxCompQueue(); // slot 442 div=0x9e9d
    virtual IOReturn getTxCompQueue(); // slot 443 div=0xdf06
    virtual IOReturn getTxSubQueue(apple80211_wme_ac); // slot 444 div=0x341e
    virtual IOReturn getTxPacketPool(); // slot 445 div=0x89da
    virtual IOSkywalkPacketBufferPool* getRxPacketPool(); // slot 446 div=0xfc4a
    virtual IOReturn enableDatapath(); // slot 447 div=0x0656
    virtual IOReturn disableDatapath(); // slot 448 div=0x7ddb
    virtual uint8_t getNumTxQueues(); // slot 449 div=0x8576
    virtual IOReturn getLQMSummary(apple80211_lqm_summary*); // slot 450 div=0x054a
    virtual IOReturn getEventPipeSize(); // slot 451 div=0x3e71
    virtual IOReturn createEventPipe(IO80211APIUserClient*); // slot 452 div=0x08ff
    virtual IOReturn destroyEventPipe(IO80211APIUserClient*); // slot 453 div=0x53aa
    virtual IOReturn setUserBufferInfo(IOMemoryDescriptor*, unsigned long long); // slot 454 div=0xf2e1
    virtual IOReturn postMessageIOUC(char const*, unsigned int, void*, unsigned long); // slot 455 div=0x8146
    virtual IOReturn isIOUCPipeOpened(); // slot 456 div=0x9611
    virtual IOReturn getRingMD(IO80211APIUserClient*, unsigned long long); // slot 457 div=0xeb1c
    virtual IOReturn attachPeer(ether_addr*); // slot 458 div=0x3200
    virtual IOReturn detachPeer(ether_addr*); // slot 459 div=0xeb8f
    virtual IOReturn postPeerPresenceDone(ether_addr*, bool); // slot 460 div=0x44a4
    virtual IOReturn setDebugTrafficReport(bool); // slot 461 div=0x93f6
    virtual IOReturn getDataPathInterfaceStats(apple80211_data_path_interface_stats*); // slot 462 div=0x6458
    virtual IOReturn getTotalRxUnicastFrames(apple80211_tracker_interface_stats&); // slot 463 div=0x6609
    virtual IOReturn getDataPathPeerStats(apple80211_data_path_peer_stats*); // slot 464 div=0x2f5d
    virtual IOReturn getLastQueuePacketTime(ether_addr*); // slot 465 div=0xf46c
    virtual IOReturn getLastRxUnicastLinkActivityTime(ether_addr*); // slot 466 div=0x74fc
    virtual IOReturn updateInterfaceDataStats(apple80211_data_path_interface_stats*); // slot 467 div=0xf921
    virtual IOReturn updatePeerDataStats(apple80211_data_path_peer_stats*); // slot 468 div=0x2b40
    virtual IOReturn logTxLatency(unsigned char*, unsigned int, unsigned long long); // slot 469 div=0xad0d
    virtual IOReturn logRxLatency(unsigned int, unsigned long long); // slot 470 div=0x7690
    virtual IOReturn getNClearTxRxLatency(apple80211_latency_all_ac*, apple80211_latency_all_ac*); // slot 471 div=0xdc65
    virtual IOReturn getLastTxTimeStamp(unsigned long long&); // slot 472 div=0xe1a5
    virtual IOReturn getLastRxTimeStamp(unsigned long long&); // slot 473 div=0x0c70
    virtual IOReturn syncDPSStats(apple82011_postMessage_dps*); // slot 474 div=0x597a
protected:
    uint8_t _pad_IO80211SkywalkInterface[0x128 - 0x120];
};
static_assert(sizeof(IO80211SkywalkInterface) == 0x128, "IO80211SkywalkInterface size must match 26C62 arm64e");

class IO80211InfraInterface : public IO80211SkywalkInterface {
    OSDeclareAbstractStructors(IO80211InfraInterface)
public:
    IOReturn registerInfraEthernetInterface(IOSkywalkEthernetInterface::RegistrationInfo* info, IOSkywalkPacketQueue** queues, uint32_t count, IOSkywalkPacketBufferPool* txPool, IOSkywalkPacketBufferPool* rxPool);
    virtual bool init() override; // slot 21 div=0x4a6a
    virtual void free() override; // slot 22 div=0xedc5
    virtual IOReturn configureReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 137 div=0xb049
    virtual IOReturn updateReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 138 div=0xc4b2
    virtual bool start(IOService*) override; // slot 190 div=0x3c68
    virtual void stop(IOService*) override; // slot 191 div=0xb085
    virtual IOReturn setPowerState(unsigned long, IOService*) override; // slot 259 div=0x699e
    virtual bool initBSDInterfaceParameters(ifnet_init_eparams*, sockaddr_dl**) override; // slot 290 div=0xb632
    virtual bool prepareBSDInterface(__ifnet*, unsigned int) override; // slot 291 div=0xfd33
    virtual IOReturn processBSDCommand(__ifnet*, unsigned int, void*) override; // slot 296 div=0x70a2
    virtual void setInterfaceEnable(bool) override; // slot 300 div=0xe672
    virtual uint32_t getHardwareAssists() override; // slot 312 div=0xc8ff
    virtual IOReturn bpfTap(unsigned int, unsigned int) override; // slot 322 div=0xe8f3
    virtual IOReturn hwConfigNicProxyData(nicproxy_info_s*) override; // slot 352 div=0x4c7a
    virtual IOReturn postMessage(unsigned int, void*, unsigned long, bool) override; // slot 366 div=0xc1a0
    virtual IOReturn postMessageOutOfOrder(unsigned int, void*, unsigned long, bool) override; // slot 367 div=0xd97f
    virtual IOReturn recordOutputPackets(TxSubmissionDequeueStats*, TxSubmissionDequeueStats*) override; // slot 369 div=0x1bda
    virtual IOReturn logTxPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, apple80211_wme_ac, bool) override; // slot 371 div=0x7200
    virtual IOReturn logTxCompletionPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, unsigned char*, apple80211_wme_ac, int, unsigned int, bool, bool) override; // slot 372 div=0xbe51
    virtual IOReturn recordCompletionPackets(TxCompletionEnqueueStats*, TxCompletionEnqueueStats*) override; // slot 373 div=0xc91a
    virtual IOReturn inputPacket(IO80211NetworkPacket*, packet_info_tag*, ether_header*, bool*, bool) override; // slot 374 div=0x165a
    virtual IOReturn pendingPackets(unsigned char) override; // slot 377 div=0x6a50
    virtual IOReturn packetSpace(unsigned char) override; // slot 378 div=0xa7c3
    virtual IOReturn isDebounceOnGoing() override; // slot 380 div=0x5531
    virtual UInt32 linkState() override; // slot 381 div=0x22ef
    virtual IOReturn setScanningState(unsigned int, bool, apple80211_scan_data*, int) override; // slot 382 div=0xf674
    virtual IOReturn setDataPathState(bool) override; // slot 383 div=0x0881
    virtual IOReturn getScanManager() override; // slot 384 div=0x0dfa
    virtual IOReturn updateLinkParameters(apple80211_interface_availability*) override; // slot 386 div=0x7155
    virtual IOReturn updateInterfaceCoexRiskPct(unsigned long long) override; // slot 387 div=0x8ad7
    virtual IOReturn setLQM(unsigned long long) override; // slot 388 div=0xd6e0
    virtual IOReturn updateLinkStatus() override; // slot 389 div=0x1119
    virtual IOReturn updateLinkStatusGated() override; // slot 390 div=0x86eb
    virtual IOReturn setInterfaceExtendedCCA(apple80211_channel, apple80211_cca_report*) override; // slot 391 div=0xa24d
    virtual IOReturn setInterfaceCCA(apple80211_channel, int) override; // slot 392 div=0x9a4d
    virtual IOReturn setInterfaceNF(apple80211_channel, long long) override; // slot 393 div=0x526e
    virtual IOReturn setInterfaceOFDMDesense(apple80211_channel, long long) override; // slot 394 div=0x92a0
    virtual IOReturn setDebugFlags(unsigned long long, unsigned int) override; // slot 396 div=0xcc45
    virtual IOReturn debugFlags() override; // slot 397 div=0xcb86
    virtual IOReturn setInterfaceChipCounters(apple80211_stat_report*, apple80211_chip_counters_tx*, apple80211_chip_error_counters_tx*, apple80211_chip_counters_rx*) override; // slot 398 div=0xda00
    virtual IOReturn setInterfaceMIBdot11(apple80211_stat_report*, apple80211_ManagementInformationBasedot11_counters*) override; // slot 399 div=0x7c33
    virtual IOReturn setFrameStats(apple80211_stat_report*, apple80211_frame_counters*) override; // slot 400 div=0xcdb6
    virtual IOReturn setInfraSpecificFrameStats(apple80211_stat_report*, apple80211_infra_specific_stats*) override; // slot 401 div=0xec9a
    virtual IOReturn setRxDataStallStats(apple80211_stat_report*, apple80211_rx_data_stall_report*) override; // slot 402 div=0x9200
    virtual IOReturn getWmeTxCounters(unsigned long long*) override; // slot 403 div=0x959c
    virtual IOReturn setPeerManagerLogFlag(unsigned int, unsigned int, unsigned int) override; // slot 404 div=0xe9f5
    virtual IOReturn setWoWEnabled(bool) override; // slot 405 div=0x57da
    virtual bool wowEnabled() override; // slot 406 div=0xe05c
    virtual IOReturn createLinkQualityMonitor(IO80211Peer*, bool) override; // slot 418 div=0x79db
    virtual IOReturn releaseLinkQualityMonitor(IO80211Peer*) override; // slot 419 div=0x5f26
    virtual IOReturn getAssocState() override; // slot 439 div=0xf45b
    virtual IOReturn getLQMSummary(apple80211_lqm_summary*) override; // slot 450 div=0x054a
    virtual bool setLinkState(IO80211LinkState, unsigned int, bool, unsigned int, unsigned int); // slot 475 div=0x182d
    virtual IOReturn setLinkStateInternal(IO80211LinkState, unsigned int, bool, unsigned int, unsigned int); // slot 476 div=0xdede
    virtual IOReturn setCurrentApAddress(ether_addr*); // slot 477 div=0xce59
    virtual IOReturn setWCL_ADVISORTY_INFO(apple80211_wcl_advisory_info*); // slot 478 div=0x01a2
    virtual IOReturn getWCL_TX_RX_LATENCY(apple80211_wcl_tx_rx_latency*); // slot 479 div=0x758e
    virtual IOReturn setWCL_LINK_STATE_UPDATE(apple80211_wcl_update_link_state*); // slot 480 div=0xbbab
    virtual IOReturn createLQMData(); // slot 481 div=0x62ab
    virtual IOReturn setBT_COEX_FLAGS(apple80211_state_data*); // slot 482 div=0x29ab
    virtual IOReturn setMacAddress(mloAddrArray&) = 0; // slot 483 div=0x23dc
protected:
    uint8_t _pad_IO80211InfraInterface[0x130 - 0x128];
};
static_assert(sizeof(IO80211InfraInterface) == 0x130, "IO80211InfraInterface size must match 26C62 arm64e");

class IO80211InfraProtocol : public IO80211InfraInterface {
    OSDeclareAbstractStructors(IO80211InfraProtocol)
public:
    virtual IOReturn getCHANNEL(apple80211_channel_data*) = 0; // slot 484 div=0x5b21
    virtual IOReturn getPOWERSAVE(apple80211_powersave_data*) = 0; // slot 485 div=0xbdb2
    virtual IOReturn getTXPOWER(apple80211_txpower_data*) = 0; // slot 486 div=0x8c08
    virtual IOReturn getRATE(apple80211_rate_data*) = 0; // slot 487 div=0x530c
    virtual IOReturn getOP_MODE(apple80211_opmode_data*) = 0; // slot 488 div=0xdd10
    virtual IOReturn getRSSI(apple80211_rssi_data*) = 0; // slot 489 div=0x70a2
    virtual IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data*) = 0; // slot 490 div=0x768e
    virtual IOReturn getGUARD_INTERVAL(apple80211_guard_interval_data*) = 0; // slot 491 div=0xc148
    virtual IOReturn getMCS(apple80211_mcs_data*) = 0; // slot 492 div=0x1670
    virtual IOReturn getPOWER_DEBUG_INFO(apple80211_power_debug_info*) = 0; // slot 493 div=0xa045
    virtual IOReturn getHT_CAPABILITY(apple80211_ht_capability*) = 0; // slot 494 div=0x3bf7
    virtual IOReturn getMCS_VHT(apple80211_mcs_vht_data*) = 0; // slot 495 div=0x88ce
    virtual IOReturn getCHANNELS_INFO(apple80211_channels_info*) = 0; // slot 496 div=0x0f50
    virtual IOReturn getVHT_CAPABILITY(apple80211_vht_capability*) = 0; // slot 497 div=0x735a
    virtual IOReturn getROAM_PROFILE(apple80211_roam_profile_all_bands*) = 0; // slot 498 div=0x3c3e
    virtual IOReturn getCHIP_COUNTER_STATS(apple80211_chip_stats*) = 0; // slot 499 div=0xf2d1
    virtual IOReturn getDBG_GUARD_TIME_PARAMS(apple80211_dbg_guard_time_params*) = 0; // slot 500 div=0xdc89
    virtual IOReturn getLEAKY_AP_STATS_MODE(apple80211_leaky_ap_setting*) = 0; // slot 501 div=0x6d4f
    virtual IOReturn getCOUNTRY_CHANNELS(apple80211_country_channel_data*) = 0; // slot 502 div=0x1481
    virtual IOReturn getPRIVATE_MAC(apple80211_private_mac_data*) = 0; // slot 503 div=0x494a
    virtual IOReturn getRANGING_ENABLE(apple80211_ranging_enable_request_t*) = 0; // slot 504 div=0x9f13
    virtual IOReturn getRANGING_START(apple80211_ranging_start_request_t*) = 0; // slot 505 div=0x98c6
    virtual IOReturn getAWDL_RSDB_CAPS(apple80211_rsdb_capability*) = 0; // slot 506 div=0x30d9
    virtual IOReturn getTKO_PARAMS(apple80211_tko_params*) = 0; // slot 507 div=0x97a7
    virtual IOReturn getTKO_DUMP(apple80211_tko_dump*) = 0; // slot 508 div=0xcf5a
    virtual IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data*) = 0; // slot 509 div=0x017b
    virtual IOReturn getBTCOEX_PROFILE(apple80211_btcoex_profile*) = 0; // slot 510 div=0xa46e
    virtual IOReturn getBTCOEX_PROFILE_ACTIVE(apple80211_btcoex_profile_active_data*) = 0; // slot 511 div=0x8b68
    virtual IOReturn getTRAP_INFO(apple80211_trap_info_data*) = 0; // slot 512 div=0xcfce
    virtual IOReturn getTHERMAL_INDEX(apple80211_thermal_index_t*) = 0; // slot 513 div=0x1220
    virtual IOReturn getMAX_NSS_FOR_AP(apple80211_btcoex_max_nss_for_ap_data*) = 0; // slot 514 div=0xcb0f
    virtual IOReturn getBTCOEX_2G_CHAIN_DISABLE(apple80211_btcoex_2g_chain_disable*) = 0; // slot 515 div=0x113d
    virtual IOReturn getPOWER_BUDGET(apple80211_power_budget_t*) = 0; // slot 516 div=0x8af4
    virtual IOReturn getOFFLOAD_TCPKA_ENABLE(apple80211_offload_tcpka_enable_t*) = 0; // slot 517 div=0x5766
    virtual IOReturn getRANGING_CAPS(apple80211_ranging_capabilities_t*) = 0; // slot 518 div=0xf795
    virtual IOReturn getLQM_CONFIG(apple80211_lqm_config_t*) = 0; // slot 519 div=0x5ae5
    virtual IOReturn getTRAP_CRASHTRACER_MINI_DUMP(apple80211_trap_mini_dump_data*) = 0; // slot 520 div=0xbf22
    virtual IOReturn getBEACON_INFO(apple80211_beacon_info_t*) = 0; // slot 521 div=0x3997
    virtual IOReturn getCHIP_POWER_RANGE(apple80211_chip_power_limit*) = 0; // slot 522 div=0x8285
    virtual IOReturn getNSS(apple80211_nss_data*) = 0; // slot 523 div=0xa734
    virtual IOReturn getHW_ADDR(apple80211_hw_mac_address*) = 0; // slot 524 div=0xeddc
    virtual IOReturn getCHIP_DIAGS(appl80211_chip_diags_data*) = 0; // slot 525 div=0xcff5
    virtual IOReturn getHP2P_CTRL(apple80211_hp2p_ctrl*) = 0; // slot 526 div=0x11cb
    virtual IOReturn getBSS_BLACKLIST(bss_blacklist*) = 0; // slot 527 div=0xbf48
    virtual IOReturn getTXRX_CHAIN_INFO(apple80211_txrx_chain_info*) = 0; // slot 528 div=0x92a5
    virtual IOReturn getMIMO_STATUS(apple80211_mimo_status*) = 0; // slot 529 div=0xc3ae
    virtual IOReturn getCUR_PMK(apple80211_pmk*) = 0; // slot 530 div=0x76f4
    virtual IOReturn getDYNSAR_DETAIL(apple80211_dynsar_detail*) = 0; // slot 531 div=0xc5a8
    virtual IOReturn getCOUNTRY_CHANNELS_INFO(apple80211_channels_info*) = 0; // slot 532 div=0xcff2
    virtual IOReturn getLQM_SUMMARY(apple80211_lqm_summary*) = 0; // slot 533 div=0x330a
    virtual IOReturn getSLOW_WIFI_FEATURE_ENABLED(apple80211_slow_wifi_feature_enabled*) = 0; // slot 534 div=0x9900
    virtual IOReturn getTIMESYNC_INFO(apple80211_timesync_info*) = 0; // slot 535 div=0x7325
    virtual IOReturn getSENSING_CONFIG(apple80211_sensing_config_t*) = 0; // slot 536 div=0x5262
    virtual IOReturn getSENSING_DATA(apple80211_sensing_data_t*) = 0; // slot 537 div=0xe628
    virtual IOReturn getWCL_FW_HOT_CHANNELS(apple80211_fw_hot_channels*) = 0; // slot 538 div=0x8613
    virtual IOReturn getWCL_BSS_INFO(apple80211_beacon_msg*) = 0; // slot 539 div=0x82b5
    virtual IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters*) = 0; // slot 540 div=0x3623
    virtual IOReturn getWCL_GET_TX_BLANKING_STATUS(unsigned int*) = 0; // slot 541 div=0x4cd2
    virtual IOReturn getHE_COUNTERS(apple80211_he_counters_ctl*) = 0; // slot 542 div=0x3e97
    virtual IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo*) = 0; // slot 543 div=0xdea1
    virtual IOReturn getRSN_XE(apple80211_rsn_xe_data*) = 0; // slot 544 div=0x863b
    virtual IOReturn getSIB_COEX_STATUS(apple80211_sib_coex_status*) = 0; // slot 545 div=0xbc55
    virtual IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info*) = 0; // slot 546 div=0x000d
    virtual IOReturn getWCL_LOW_LATENCY_INFO_STATS(apple80211_wcl_low_latency_stats*) = 0; // slot 547 div=0x952c
    virtual IOReturn getWCL_BGSCAN_CACHE_RESULT(apple80211_bgscan_cached_network_data_list*) = 0; // slot 548 div=0x083a
    virtual IOReturn getWCL_WNM_OFFLOAD(apple80211_wcl_wnm_offload_t*) = 0; // slot 549 div=0xb838
    virtual IOReturn getWIFI_NOISE_PER_ANT(apple80211_noise_per_ant_t*) = 0; // slot 550 div=0xc937
    virtual IOReturn getFW_CLOCK_INFO(apple80211_fw_clock_info*) = 0; // slot 551 div=0x0daa
    virtual IOReturn getTIMESYNC_STATS(apple80211_timesync_stats*) = 0; // slot 552 div=0x377e
    virtual IOReturn getSYSTEM_SLEEP_CONFIG(apple80211_system_sleep_config*) = 0; // slot 553 div=0x9d6e
    virtual IOReturn getSMARTCCA_OPMODE(apple80211_smartcca_opmode*) = 0; // slot 554 div=0xf35e
    virtual IOReturn getLQM_STATISTICS(apple80211_lqm_statistics*) = 0; // slot 555 div=0x036e
    virtual IOReturn getHE_CAPABILITY(apple80211_he_capability*) = 0; // slot 556 div=0x9b62
    virtual IOReturn getDEVICE_ORIENTATION(apple80211_device_orientation*) = 0; // slot 557 div=0xd6ac
    virtual IOReturn getACCESSORY_STATE(apple80211_device_accessory_info*) = 0; // slot 558 div=0x58d2
    virtual IOReturn getP2P_DEVICE_CAPABILITY(apple80211_p2p_device_capability*) = 0; // slot 559 div=0x7d1e
    virtual IOReturn getPOWERTABLE_VERSION(apple80211_powertable_version_data*) = 0; // slot 560 div=0x1cc6
    virtual IOReturn getMCS_HE(apple80211_mcs_he_data*) = 0; // slot 561 div=0xe815
    virtual IOReturn getMCS_BE(apple80211_mcs_be_data*) = 0; // slot 562 div=0xe01e
    virtual IOReturn getROAM_SLEEP_HISTORY(apple80211_roam_sleep_history*) = 0; // slot 563 div=0x3bb6
    virtual IOReturn getSENSING_GET_INFO(apple80211_sensing_info_t*) = 0; // slot 564 div=0x3163
    virtual IOReturn getCSI_FIRMWARE_STATS(apple80211_firmware_csi_stats_t*) = 0; // slot 565 div=0x1019
    virtual IOReturn setCIPHER_KEY(apple80211_key*) = 0; // slot 566 div=0xa417
    virtual IOReturn setCHANNEL(apple80211_channel_data*) = 0; // slot 567 div=0x856e
    virtual IOReturn setPOWERSAVE(apple80211_powersave_data*) = 0; // slot 568 div=0x9ca4
    virtual IOReturn setTXPOWER(apple80211_txpower_data*) = 0; // slot 569 div=0x1551
    virtual IOReturn setRATE(apple80211_rate_data*) = 0; // slot 570 div=0xcb60
    virtual IOReturn setIBSS_MODE(apple80211_network_data*) = 0; // slot 571 div=0x771b
    virtual IOReturn setAP_MODE(apple80211_apmode_data*) = 0; // slot 572 div=0xfb5f
    virtual IOReturn setIE(apple80211_ie_data*) = 0; // slot 573 div=0x0fb7
    virtual IOReturn setWOW_TEST(apple80211_wow_test_data*) = 0; // slot 574 div=0x06b0
    virtual IOReturn setCLEAR_PMKSA_CACHE(void*) = 0; // slot 575 div=0x5d5f
    virtual IOReturn setVIRTUAL_IF_CREATE(apple80211_virt_if_create_data*) = 0; // slot 576 div=0x1d1f
    virtual IOReturn setHT_CAPABILITY(apple80211_ht_capability*) = 0; // slot 577 div=0x8ba1
    virtual IOReturn setOFFLOAD_ARP(apple80211_offload_arp_data*) = 0; // slot 578 div=0x18ad
    virtual IOReturn setOFFLOAD_NDP(apple80211_offload_ndp_data*) = 0; // slot 579 div=0xe161
    virtual IOReturn setGAS_REQ(apple80211_gas_query_t*) = 0; // slot 580 div=0xbb07
    virtual IOReturn setVHT_CAPABILITY(apple80211_vht_capability*) = 0; // slot 581 div=0x6de6
    virtual IOReturn setROAM_PROFILE(apple80211_roam_profile_all_bands*) = 0; // slot 582 div=0xe653
    virtual IOReturn setDBG_GUARD_TIME_PARAMS(apple80211_dbg_guard_time_params*) = 0; // slot 583 div=0x4d6d
    virtual IOReturn setLEAKY_AP_STATS_MODE(apple80211_leaky_ap_setting*) = 0; // slot 584 div=0xb724
    virtual IOReturn setPRIVATE_MAC(apple80211_private_mac_data*) = 0; // slot 585 div=0x48b5
    virtual IOReturn setRESET_CHIP(apple80211_reset_command*) = 0; // slot 586 div=0x4711
    virtual IOReturn setCRASH(apple80211_crash_command*) = 0; // slot 587 div=0x3b64
    virtual IOReturn setRANGING_ENABLE(apple80211_ranging_enable_request_t*) = 0; // slot 588 div=0x92e0
    virtual IOReturn setRANGING_START(apple80211_ranging_start_request_t*) = 0; // slot 589 div=0x611c
    virtual IOReturn setRANGING_AUTHENTICATE(apple80211_ranging_authenticate_request_t*) = 0; // slot 590 div=0xc898
    virtual IOReturn setTKO_PARAMS(apple80211_tko_params*) = 0; // slot 591 div=0xe6c3
    virtual IOReturn setBTCOEX_PROFILE(apple80211_btcoex_profile*) = 0; // slot 592 div=0x7639
    virtual IOReturn setBTCOEX_PROFILE_ACTIVE(apple80211_btcoex_profile_active_data*) = 0; // slot 593 div=0x2ee6
    virtual IOReturn setTHERMAL_INDEX(apple80211_thermal_index_t*) = 0; // slot 594 div=0x6c42
    virtual IOReturn setBTCOEX_2G_CHAIN_DISABLE(apple80211_btcoex_2g_chain_disable*) = 0; // slot 595 div=0x6e07
    virtual IOReturn setPOWER_BUDGET(apple80211_power_budget_t*) = 0; // slot 596 div=0x63eb
    virtual IOReturn setOFFLOAD_TCPKA_ENABLE(apple80211_offload_tcpka_enable_t*) = 0; // slot 597 div=0x71d1
    virtual IOReturn setLQM_CONFIG(apple80211_lqm_config_t*) = 0; // slot 598 div=0xa80d
    virtual IOReturn setDYNAMIC_RSSI_WINDOW_CONFIG(apple80211_dynamic_rssi_window_config*) = 0; // slot 599 div=0xcc60
    virtual IOReturn setUSB_HOST_NOTIFICATION(apple80211_usb_host_notification_data*) = 0; // slot 600 div=0x76c8
    virtual IOReturn setHP2P_CTRL(apple80211_hp2p_ctrl*) = 0; // slot 601 div=0x4177
    virtual IOReturn setBSS_BLACKLIST(bss_blacklist*) = 0; // slot 602 div=0x3766
    virtual IOReturn setSET_PROPERTY(apple80211_set_property_unserialized_data*) = 0; // slot 603 div=0x0fbb
    virtual IOReturn setROAM_CACHE_UPDATE(apple80211_roam_cache_data*) = 0; // slot 604 div=0xb6a6
    virtual IOReturn setPM_MODE(apple80211_pm_mode*) = 0; // slot 605 div=0xd873
    virtual IOReturn setREALTIME_QOS_MSCS(apple80211_state_data*) = 0; // slot 606 div=0xcbea
    virtual IOReturn setSENSING_CONFIG(apple80211_sensing_config_t*) = 0; // slot 607 div=0xc40f
    virtual IOReturn setSENSING_ENABLE(apple80211_sensing_enable_t*) = 0; // slot 608 div=0x0d0f
    virtual IOReturn setWCL_LEAVE_NETWORK(apple80211_leave_network*) = 0; // slot 609 div=0xae73
    virtual IOReturn setWCL_REASSOC(apple80211_reassoc*) = 0; // slot 610 div=0x8b5d
    virtual IOReturn setWCL_SET_ROAM_LOCK(apple80211_set_roam_lock*) = 0; // slot 611 div=0x29f8
    virtual IOReturn setWCL_LEGACY_ROAM_PROFILE_CONFIG(apple80211_legacy_roam_profile_config*) = 0; // slot 612 div=0xb923
    virtual IOReturn setWCL_ROAM_PROFILE_CONFIG(apple80211_roam_profile_config*) = 0; // slot 613 div=0xdd45
    virtual IOReturn setWCL_ROAM_USER_CACHE(apple80211_user_roam_cache*) = 0; // slot 614 div=0x96b9
    virtual IOReturn setWCL_SCAN_ABORT(void*) = 0; // slot 615 div=0x6c10
    virtual IOReturn setWCL_REAL_TIME_MODE(apple80211_wcl_real_time_mode*) = 0; // slot 616 div=0x1e10
    virtual IOReturn setWCL_ARP_MODE(apple80211_wcl_arp_mode*) = 0; // slot 617 div=0xb08c
    virtual IOReturn setWCL_JOIN_ABORT(apple80211_wcl_abort_join*) = 0; // slot 618 div=0xa6f3
    virtual IOReturn setWCL_TRIGGER_CC(triggerCC*) = 0; // slot 619 div=0x35ea
    virtual IOReturn setWCL_SCAN_REQ(apple80211ScanRequest*) = 0; // slot 620 div=0xf8ef
    virtual IOReturn setWCL_ASSOCIATE(apple80211AssocCandidates*) = 0; // slot 621 div=0xf211
    virtual IOReturn setWCL_QOS_PARAMS(apple80211_wcl_qos_params*) = 0; // slot 622 div=0x0186
    virtual IOReturn setWCL_LINK_UP_DONE(void*) = 0; // slot 623 div=0xeac9
    virtual IOReturn setWCL_SET_SCAN_HOME_AWAY_TIME(scanHomeAndAwayTime*) = 0; // slot 624 div=0xda6f
    virtual IOReturn setVOICE_IND_STATE(apple80211_voice_ind_state*) = 0; // slot 625 div=0x057f
    virtual IOReturn setRSN_XE(apple80211_rsn_xe_data*) = 0; // slot 626 div=0x7675
    virtual IOReturn setMWS_ACCESSORY_POWER_LIMIT_WIFI_ENH(apple80211_mws_accessory_power_limit*) = 0; // slot 627 div=0x9f61
    virtual IOReturn setWCL_ULOFDMA_STATE(apple80211_wcl_ulofdma_state*) = 0; // slot 628 div=0x7470
    virtual IOReturn setWCL_ACTION_FRAME(apple80211_wcl_action_frame*) = 0; // slot 629 div=0x3888
    virtual IOReturn setGAS_ABORT(void*) = 0; // slot 630 div=0x6e66
    virtual IOReturn setOS_FEATURE_FLAGS(apple80211_feature_flags*) = 0; // slot 631 div=0xde71
    virtual IOReturn setDHCP_RENEWAL_DATA(apple80211_dhcp_renewal_data*) = 0; // slot 632 div=0xd7e7
    virtual IOReturn setBATTERY_POWERSAVE_CONFIG(apple80211_battery_ps_config*) = 0; // slot 633 div=0x57d1
    virtual IOReturn setMIMO_CONFIG(apple80211_mimo_config*) = 0; // slot 634 div=0x5e24
    virtual IOReturn setWCL_CONFIG_BG_MOTIONPROFILE(apple80211_bg_motion_profile*) = 0; // slot 635 div=0x1756
    virtual IOReturn setWCL_CONFIG_BG_NETWORK(apple80211_bg_network*) = 0; // slot 636 div=0x0f3f
    virtual IOReturn setWCL_CONFIG_BGSCAN(apple80211_bg_scan*) = 0; // slot 637 div=0xbcfc
    virtual IOReturn setWCL_CONFIG_BG_PARAMS(apple80211_bg_params*) = 0; // slot 638 div=0x68ec
    virtual IOReturn setPOWER_PROFILE(apple80211_power_profile*) = 0; // slot 639 div=0xd4b3
    virtual IOReturn setHEARTBEAT(void*) = 0; // slot 640 div=0x6908
    virtual IOReturn setINTERFACE_SETTING(apple80211_interface_setting*) = 0; // slot 641 div=0x87a3
    virtual IOReturn setBYPASS_TX_POWER_CAP(apple80211_bypass_tx_power_cap*) = 0; // slot 642 div=0x8ed3
    virtual IOReturn setFACETIME_WIFICALLING_PARAMS(apple80211_facetime_wificalling_params*) = 0; // slot 643 div=0x16ab
    virtual IOReturn setIPV4_PARAMS(apple80211_ipv4_params*) = 0; // slot 644 div=0x36d5
    virtual IOReturn setWCL_WNM_OPS(apple80211_wcl_wnm_config_t*) = 0; // slot 645 div=0x904f
    virtual IOReturn setWCL_WNM_OFFLOAD(apple80211_wcl_wnm_offload_t*) = 0; // slot 646 div=0xa005
    virtual IOReturn setWCL_LIMITED_AGGREGATION(apple80211_limited_aggregation_config*) = 0; // slot 647 div=0x433e
    virtual IOReturn setWCL_BCN_MUTE_CONFIG(apple80211_bcn_mute_config*) = 0; // slot 648 div=0x4cda
    virtual IOReturn setEAP_FILTER_CONFIG(apple80211_eap_filter_config*) = 0; // slot 649 div=0x1c62
    virtual IOReturn setWOW_LOW_POWER_MODE(apple80211_wow_low_power_mode*) = 0; // slot 650 div=0xbe18
    virtual IOReturn setDUAL_POWER_MODE(apple80211_dual_power_mode_params*) = 0; // slot 651 div=0xdd84
    virtual IOReturn setWCL_UPDATE_FAST_LANE(apple80211_fastlane*) = 0; // slot 652 div=0xeac0
    virtual IOReturn setVIRTUAL_IF_STATE(apple80211_virtual_if_state*) = 0; // slot 653 div=0x1452
    virtual IOReturn setWCL_ASSOCIATED_SLEEP(apple80211_associated_sleep_config*) = 0; // slot 654 div=0x72f0
    virtual IOReturn setCONGESTION_CTRL_IND(apple80211_congestion_control_indication*) = 0; // slot 655 div=0x9813
    virtual IOReturn setSTAND_ALONE_MODE_STATE(apple80211_standalone_state*) = 0; // slot 656 div=0x148c
    virtual IOReturn setIPV6_PARAMS(apple80211_ipv6_params*) = 0; // slot 657 div=0x1ffa
    virtual IOReturn setINFRA_ENUMERATED(apple80211_infra_enumerated*) = 0; // slot 658 div=0xedc4
    virtual IOReturn setLMTPC_CONFIG(apple80211_lmtpc_config*) = 0; // slot 659 div=0x0b12
    virtual IOReturn setTRAFFIC_ENG_PARAMS(apple80211_traffic_eng_params*) = 0; // slot 660 div=0x189d
    virtual IOReturn setLE_SCAN_PARAM(apple80211_le_scan_params*) = 0; // slot 661 div=0x0ec3
    virtual IOReturn setTIMESYNC_GPIO(apple80211_timesync_gpio*) = 0; // slot 662 div=0x42c2
    virtual IOReturn setHOST_CLOCK_INFO(apple80211_host_clock_info*) = 0; // slot 663 div=0x80df
    virtual IOReturn setFW_CLOCK_SOURCE(apple80211_fw_clock_source*) = 0; // slot 664 div=0xe3f2
    virtual IOReturn setTIMESYNC_TX_POLICY(apple80211_timesync_tx_policy*) = 0; // slot 665 div=0xd89d
    virtual IOReturn setTIMESYNC_RX_POLICY(apple80211_timesync_rx_policy*) = 0; // slot 666 div=0xb9f0
    virtual IOReturn setTIMESTAMPING_EN(apple80211_timestamping_en*) = 0; // slot 667 div=0xbe5f
    virtual IOReturn setWCL_SOI_CONFIG(appl80211_sleep_on_inactivity_config*) = 0; // slot 668 div=0x8264
    virtual IOReturn setMWS_TIME_SHARING_WIFI_ENH(apple80211_mws_time_sharing*) = 0; // slot 669 div=0x527d
    virtual IOReturn setMWS_WIFI_TYPE_7_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) = 0; // slot 670 div=0x999f
    virtual IOReturn setMWS_COEX_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) = 0; // slot 671 div=0xde94
    virtual IOReturn setMWS_DISABLE_OCL_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) = 0; // slot 672 div=0x0ba7
    virtual IOReturn setMWS_RFEM_CONFIG_WIFI_ENH(apple80211_mws_rfem_config*) = 0; // slot 673 div=0xb017
    virtual IOReturn setMWS_ASSOC_PROTECTION_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) = 0; // slot 674 div=0xe24e
    virtual IOReturn setMWS_SCAN_FREQ_WIFI_ENH(apple80211_mws_scan_freq*) = 0; // slot 675 div=0xe4be
    virtual IOReturn setMWS_SCAN_FREQ_MODE_WIFI_ENH(apple80211_mws_scan_freq_mode*) = 0; // slot 676 div=0x1812
    virtual IOReturn setMWS_CONDITION_ID_BITMAP_WIFI_ENH(apple80211_mws_condition_id_config*) = 0; // slot 677 div=0x95d1
    virtual IOReturn setMWS_ANTENNA_SELECTION_WIFI_ENH(apple80211_mws_antenna_selection*) = 0; // slot 678 div=0xb353
    virtual IOReturn setNDD_REQ(apple80211_ndd_data*) = 0; // slot 679 div=0x83f1
    virtual IOReturn setDBRG_ENTROPY(apple80211_drbg_entropy*) = 0; // slot 680 div=0x42ab
    virtual IOReturn setSDB_ENABLE(apple80211_sdb_enable*) = 0; // slot 681 div=0xcc0c
    virtual IOReturn setBTCOEX_EXT_PROFILE(apple80211_btcoex_ext_profile*) = 0; // slot 682 div=0xf038
    virtual IOReturn setDEVICE_ORIENTATION(apple80211_device_orientation*) = 0; // slot 683 div=0x15eb
    virtual IOReturn setACCESSORY_STATE(apple80211_device_accessory_info*) = 0; // slot 684 div=0x6406
    virtual IOReturn setOS_ELIGIBILITY(apple80211_os_eligibility*) = 0; // slot 685 div=0xd74b
    virtual IOReturn setTX_MODE_CONFIG(apple80211_tx_mode_config*) = 0; // slot 686 div=0xd0f8
    virtual IOReturn setELNA_POWER_GAIN(apple80211_elna_power_gain*) = 0; // slot 687 div=0x20a1
    virtual IOReturn setBW_CHANGE(apple80211_bw_change*) = 0; // slot 688 div=0xd43a
    virtual IOReturn setRC2_BT_COEX_PARAM(apple80211_rc2_bt_coex_param*) = 0; // slot 689 div=0x83e8
};
static_assert(sizeof(IO80211InfraProtocol) == 0x130, "IO80211InfraProtocol size must match 26C62 arm64e");

class IO80211VirtualInterface : public IO80211SkywalkInterface {
    OSDeclareAbstractStructors(IO80211VirtualInterface)
public:
    IOReturn bpfTapInput(IO80211Buffer* buf, uint32_t dlt, void* meta, size_t metaLen);
    void postSyncStateChanged();
    virtual void free() override; // slot 22 div=0xedc5
    virtual IOReturn configureReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 137 div=0xb049
    virtual IOReturn updateReport(IOReportChannelList*, unsigned int, void*, void*) override; // slot 138 div=0xc4b2
    virtual bool start(IOService*) override; // slot 190 div=0x3c68
    virtual void stop(IOService*) override; // slot 191 div=0xb085
    virtual bool terminate(unsigned int) override; // slot 198 div=0x5ec5
    virtual bool attach(IOService*) override; // slot 212 div=0x9be9
    virtual void detach(IOService*) override; // slot 213 div=0x7318
    virtual IOReturn newUserClient(task*, void*, unsigned int, OSDictionary*, IOUserClient**) override; // slot 244 div=0x82cd
    virtual const char* stringFromReturn(int) override; // slot 246 div=0x37ce
    virtual IOReturn setPowerState(unsigned long, IOService*) override; // slot 259 div=0x699e
    virtual IOReturn enable(unsigned int) override; // slot 272 div=0xa4ed
    virtual bool prepareBSDInterface(__ifnet*, unsigned int) override; // slot 291 div=0xfd33
    virtual IOReturn processBSDCommand(__ifnet*, unsigned int, void*) override; // slot 296 div=0x70a2
    virtual void setInterfaceEnable(bool) override; // slot 300 div=0xe672
    virtual IOReturn getFeatureFlags() override; // slot 317 div=0x06f2
    virtual IOReturn bpfTap(unsigned int, unsigned int) override; // slot 322 div=0xe8f3
    virtual IOReturn setMulticastAddresses(ether_addr const*, unsigned int) override; // slot 348 div=0xf6b1
    virtual IO80211PeerManager* createPeerManager() override; // slot 364 div=0x851f
    virtual IOReturn postMessage(unsigned int, void*, unsigned long, bool) override; // slot 366 div=0xc1a0
    virtual IOReturn logTxPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, apple80211_wme_ac, bool) override; // slot 371 div=0x7200
    virtual IOReturn logTxCompletionPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, unsigned char*, apple80211_wme_ac, int, unsigned int, bool, bool) override; // slot 372 div=0xbe51
    virtual IOReturn inputPacket(IO80211NetworkPacket*, packet_info_tag*, ether_header*, bool*, bool) override; // slot 374 div=0x165a
    virtual IOReturn logSkywalkTxReqPacket(IO80211NetworkPacket*, PacketSkywalkScratch*, unsigned char*, apple80211_wme_ac, bool) override; // slot 376 div=0x55df
    virtual IOReturn pendingPackets(unsigned char) override; // slot 377 div=0x6a50
    virtual IOReturn packetSpace(unsigned char) override; // slot 378 div=0xa7c3
    virtual UInt32 linkState() override; // slot 381 div=0x22ef
    virtual IOReturn setScanningState(unsigned int, bool, apple80211_scan_data*, int) override; // slot 382 div=0xf674
    virtual IOReturn updateLinkParameters(apple80211_interface_availability*) override; // slot 386 div=0x7155
    virtual IOReturn updateInterfaceCoexRiskPct(unsigned long long) override; // slot 387 div=0x8ad7
    virtual IOReturn setInterfaceNF(apple80211_channel, long long) override; // slot 393 div=0x526e
    virtual IOReturn setDebugFlags(unsigned long long, unsigned int) override; // slot 396 div=0xcc45
    virtual IOReturn debugFlags() override; // slot 397 div=0xcb86
    virtual IOReturn setInterfaceChipCounters(apple80211_stat_report*, apple80211_chip_counters_tx*, apple80211_chip_error_counters_tx*, apple80211_chip_counters_rx*) override; // slot 398 div=0xda00
    virtual IOReturn setInterfaceMIBdot11(apple80211_stat_report*, apple80211_ManagementInformationBasedot11_counters*) override; // slot 399 div=0x7c33
    virtual IOReturn setFrameStats(apple80211_stat_report*, apple80211_frame_counters*) override; // slot 400 div=0xcdb6
    virtual IOReturn setInfraSpecificFrameStats(apple80211_stat_report*, apple80211_infra_specific_stats*) override; // slot 401 div=0xec9a
    virtual IOReturn getWmeTxCounters(unsigned long long*) override; // slot 403 div=0x959c
    virtual IOReturn setWoWEnabled(bool) override; // slot 405 div=0x57da
    virtual bool wowEnabled() override; // slot 406 div=0xe05c
    virtual IOReturn printDataPath(userPrintCtx*) override; // slot 407 div=0xea24
    virtual IOReturn findOrCreateFlowQueue(IO80211FlowQueueHash) override; // slot 409 div=0xe9da
    virtual IOReturn findOrCreateFlowQueueWithCache(IO80211FlowQueueHash, bool*) override; // slot 410 div=0xb674
    virtual IOReturn findExistingFlowQueue(IO80211FlowQueueHash) override; // slot 411 div=0xa549
    virtual IOReturn removePacketQueue(IO80211FlowQueueHash const*) override; // slot 412 div=0x5eb8
    virtual IOReturn flushPacketQueues() override; // slot 413 div=0x6719
    virtual IOReturn cachePeer(ether_addr*, unsigned int*) override; // slot 414 div=0xefb0
    virtual IOReturn shouldLog(unsigned long long) override; // slot 415 div=0x4560
    virtual IOReturn vlogDebug(unsigned long long, char const*, char*) override; // slot 416 div=0x76c1
    virtual IOReturn vlogDebugBPF(unsigned long long, char const*, char*) override; // slot 417 div=0x4fcb
    virtual IO80211P2PSkywalkPeerManager* getP2PSkywalkPeerMgr() override; // slot 420 div=0xb86b
    virtual IOReturn findPeer(ether_addr&) override; // slot 422 div=0x5ba0
    virtual IOReturn getEventPipeSize() override; // slot 451 div=0x3e71
    virtual IOReturn createEventPipe(IO80211APIUserClient*) override; // slot 452 div=0x08ff
    virtual bool init(IO80211Controller*, ether_addr*, unsigned int, char const*); // slot 475 div=0x1002
    virtual bool setLinkState(IO80211LinkState, unsigned int); // slot 476 div=0x1344
    virtual IOReturn forwardPacket(IO80211NetworkPacket*); // slot 477 div=0x5bb7
    virtual IOReturn handleIoctl(__ifnet*, unsigned long, void*); // slot 478 div=0x977e
    virtual IOReturn addPeerToCache(unsigned char*); // slot 479 div=0xd356
    virtual IOReturn deletePeerFromCache(unsigned char*); // slot 480 div=0x6c78
    virtual IOReturn handleDebugCmd(apple80211_debug_command*); // slot 481 div=0xb313
    virtual IOReturn getPeerSlotDataStats(ether_addr*, bool, peerSlotDataStats*); // slot 482 div=0x7dcc
    virtual IOReturn getPeerDataStats(ether_addr*, bool, packetCounters_t*); // slot 483 div=0x728e
    virtual IOReturn clearPeerDataStats(ether_addr*, bool); // slot 484 div=0x9b18
    virtual void setAwdlCurrentChannelSequenceIndex(unsigned int); // slot 485 div=0xa623
    virtual IOReturn isOutputFlowControlled(); // slot 486 div=0x495a
    virtual IOReturn setOutputFlowControlled(); // slot 487 div=0x2d4d
    virtual IOReturn clearOutputFlowControlled(); // slot 488 div=0x76f3
    virtual IOReturn flushFlowQueues(ether_addr*); // slot 489 div=0xafa7
    virtual IOReturn configureAQMOutput(); // slot 490 div=0x5739
    virtual IOReturn attachToBpf(); // slot 491 div=0xff58
    virtual IOReturn configureIfnet(); // slot 492 div=0x11b5
    virtual IOReturn reset(); // slot 493 div=0x4bca
    virtual IOReturn dupAndTransmitMcastPacket(IO80211NetworkPacket*, unsigned char*, unsigned char*); // slot 494 div=0x93ac
    virtual IOReturn freeMulticastPacket(IO80211NetworkPacket*); // slot 495 div=0xa931
    virtual IOReturn triggerAWDLMulticastTx(unsigned int, unsigned char); // slot 496 div=0x32b6
    virtual IOReturn p2pMulticastTx(IO80211NetworkPacket**, unsigned int); // slot 497 div=0x1b70
    virtual IOReturn p2pMulticastTx(unsigned int, bool); // slot 498 div=0x5162
    virtual IOReturn signalMulticastPackets(unsigned int, unsigned int); // slot 499 div=0xb43c
    virtual UInt64 getTotalUnicastInputPacketCount(); // slot 500 div=0x0917
    virtual IOReturn getTotalUnicastOutputPacketCount(); // slot 501 div=0xbe86
    virtual IOReturn sendPendingPacketsToStack(IO80211NetworkPacket**, unsigned int); // slot 502 div=0xc10d
    virtual IOReturn freePendingPackets(IO80211NetworkPacket**, unsigned int); // slot 503 div=0xafb5
    virtual IOReturn setMacAddress(ether_addr&) = 0; // slot 504 div=0x3a0f
    virtual IOReturn _RESERVEDIO80211VirtualInterface0(); // slot 505 div=0x3696
    virtual IOReturn _RESERVEDIO80211VirtualInterface1(); // slot 506 div=0xf1fb
    virtual IOReturn _RESERVEDIO80211VirtualInterface2(); // slot 507 div=0x3f22
    virtual IOReturn _RESERVEDIO80211VirtualInterface3(); // slot 508 div=0x0a8c
    virtual IOReturn _RESERVEDIO80211VirtualInterface4(); // slot 509 div=0x575b
    virtual IOReturn _RESERVEDIO80211VirtualInterface5(); // slot 510 div=0x8e9b
    virtual IOReturn _RESERVEDIO80211VirtualInterface6(); // slot 511 div=0x43ef
    virtual IOReturn _RESERVEDIO80211VirtualInterface7(); // slot 512 div=0xb70d
    virtual IOReturn _RESERVEDIO80211VirtualInterface8(); // slot 513 div=0xf0fb
    virtual IOReturn _RESERVEDIO80211VirtualInterface9(); // slot 514 div=0x3d4f
    virtual IOReturn _RESERVEDIO80211VirtualInterface10(); // slot 515 div=0x3e7a
    virtual IOReturn _RESERVEDIO80211VirtualInterface11(); // slot 516 div=0xc166
    virtual IOReturn _RESERVEDIO80211VirtualInterface12(); // slot 517 div=0xe3ef
    virtual IOReturn _RESERVEDIO80211VirtualInterface13(); // slot 518 div=0xecd4
    virtual IOReturn _RESERVEDIO80211VirtualInterface14(); // slot 519 div=0x40ad
    virtual IOReturn _RESERVEDIO80211VirtualInterface15(); // slot 520 div=0xdbf6
protected:
    uint8_t _pad_IO80211VirtualInterface[0x130 - 0x128];
};
static_assert(sizeof(IO80211VirtualInterface) == 0x130, "IO80211VirtualInterface size must match 26C62 arm64e");

class IO80211AWDLProtocol : public IO80211VirtualInterface {
    OSDeclareAbstractStructors(IO80211AWDLProtocol)
public:
    virtual IOReturn getSSID(apple80211_ssid_data*) = 0; // slot 521 div=0xd6ef
    virtual IOReturn getCHANNEL(apple80211_channel_data*) = 0; // slot 522 div=0x8289
    virtual IOReturn getBSSID(apple80211_bssid_data*) = 0; // slot 523 div=0xc373
    virtual IOReturn getSTATE(apple80211_state_data*) = 0; // slot 524 div=0x34d7
    virtual IOReturn getAWDL_SYNC_PARAMS(apple80211_awdl_sync_params*) = 0; // slot 525 div=0xa444
    virtual IOReturn getAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled*) = 0; // slot 526 div=0xd46a
    virtual IOReturn getAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(apple80211_awdl_extension_state_machine_parameter*) = 0; // slot 527 div=0x4b24
    virtual IOReturn getAWDL_ELECTION_ID(apple80211_awdl_election_id*) = 0; // slot 528 div=0x5937
    virtual IOReturn getAWDL_ELECTION_METRIC(apple80211_awdl_election_metric*) = 0; // slot 529 div=0xf360
    virtual IOReturn getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence*) = 0; // slot 530 div=0xc9e7
    virtual IOReturn getPEER_CACHE_MAXIMUM_SIZE(apple80211_peer_cache_maximum_size*) = 0; // slot 531 div=0xf6ac
    virtual IOReturn getAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel*) = 0; // slot 532 div=0x838f
    virtual IOReturn getAWDL_SYNC_STATE(apple80211_awdl_sync_state*) = 0; // slot 533 div=0xfd6b
    virtual IOReturn getAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds*) = 0; // slot 534 div=0xe445
    virtual IOReturn getAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode*) = 0; // slot 535 div=0xf50f
    virtual IOReturn getAWDL_ELECTION_PARAMS(apple80211_awdl_election_params*) = 0; // slot 536 div=0xffee
    virtual IOReturn getAWDL_DEVICE_CAPABILITIES(apple80211_awdl_device_capabilities*) = 0; // slot 537 div=0xae8a
    virtual IOReturn getAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel*) = 0; // slot 538 div=0x6d17
    virtual IOReturn getAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode*) = 0; // slot 539 div=0x3dff
    virtual IOReturn getAWDL_MIN_RATE(apple80211_awdl_min_rate*) = 0; // slot 540 div=0xc159
    virtual IOReturn getAWDL_ENCRYPTION_TYPE(apple80211_encrypt*) = 0; // slot 541 div=0x5aa7
    virtual IOReturn getAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period*) = 0; // slot 542 div=0xbc5b
    virtual IOReturn getAWDL_DEV_STATS(apple80211_awdl_dev_stats*) = 0; // slot 543 div=0xc5da
    virtual IOReturn getAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config*) = 0; // slot 544 div=0xb8a9
    virtual IOReturn getAWDL_CCA(apple80211_awdl_cca*) = 0; // slot 545 div=0xabe7
    virtual IOReturn getAWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES(apple80211_awdl_cap*) = 0; // slot 546 div=0xb4a0
    virtual IOReturn getLLW_PARAMS(apple80211_llw_params*) = 0; // slot 547 div=0xc542
    virtual IOReturn setSSID(apple80211_ssid_data*) = 0; // slot 548 div=0x8285
    virtual IOReturn setCHANNEL(apple80211_channel_data*) = 0; // slot 549 div=0x3fcb
    virtual IOReturn setAWDL_SYNC_PARAMS(apple80211_awdl_sync_params*) = 0; // slot 550 div=0xe278
    virtual IOReturn setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled*) = 0; // slot 551 div=0xfad8
    virtual IOReturn setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(apple80211_awdl_extension_state_machine_parameter*) = 0; // slot 552 div=0x6368
    virtual IOReturn setAWDL_ELECTION_ID(apple80211_awdl_election_id*) = 0; // slot 553 div=0x83b9
    virtual IOReturn setAWDL_BSSID(apple80211_awdl_bssid*) = 0; // slot 554 div=0xe697
    virtual IOReturn setAWDL_ELECTION_METRIC(apple80211_awdl_election_metric*) = 0; // slot 555 div=0xb5ed
    virtual IOReturn setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence*) = 0; // slot 556 div=0x12de
    virtual IOReturn setAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel*) = 0; // slot 557 div=0x041d
    virtual IOReturn setAWDL_SYNC_STATE(apple80211_awdl_sync_state*) = 0; // slot 558 div=0x5585
    virtual IOReturn setAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds*) = 0; // slot 559 div=0x621f
    virtual IOReturn setAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode*) = 0; // slot 560 div=0xbb5c
    virtual IOReturn setPEER_CACHE_CONTROL(apple80211_peer_cache_control*) = 0; // slot 561 div=0x11ca
    virtual IOReturn setAWDL_OOB_REQUEST(apple80211_awdl_oob_request*) = 0; // slot 562 div=0xb450
    virtual IOReturn setAWDL_SYNC_FRAME_TEMPLATE(apple80211_awdl_sync_frame_template*) = 0; // slot 563 div=0x329e
    virtual IOReturn setAWDL_ELECTION_PARAMS(apple80211_awdl_election_params*) = 0; // slot 564 div=0x85ef
    virtual IOReturn setAWDL_PEER_TRAFFIC_REGISTRATION(apple80211_awdl_peer_traffic_registration*) = 0; // slot 565 div=0x0530
    virtual IOReturn setAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel*) = 0; // slot 566 div=0x3b8e
    virtual IOReturn setAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode*) = 0; // slot 567 div=0x5ae2
    virtual IOReturn setAWDL_MIN_RATE(apple80211_awdl_min_rate*) = 0; // slot 568 div=0xf50c
    virtual IOReturn setAWDL_ENCRYPTION_KEYS(apple80211_key*) = 0; // slot 569 div=0x301e
    virtual IOReturn setAWDL_ENCRYPTION_TYPE(apple80211_encrypt*) = 0; // slot 570 div=0xe522
    virtual IOReturn setAWDL_OOB_AUTO_REQUEST(apple80211_awdl_oob_request*) = 0; // slot 571 div=0x849f
    virtual IOReturn setAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period*) = 0; // slot 572 div=0x3cdc
    virtual IOReturn setAWDL_AWDL_ADVERTISERS(awdl_peer_advert_add*) = 0; // slot 573 div=0x436d
    virtual IOReturn setAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config*) = 0; // slot 574 div=0x9193
    virtual IOReturn setAWDL_DFSP_UCSA_CONFIG(apple80211_awdl_dfsp_ucsa_config*) = 0; // slot 575 div=0x7e0c
    virtual IOReturn setCOMPANION_SKYWALK_IF_CREATE(apple80211_companion_skywalk_if_create*) = 0; // slot 576 div=0xc2e3
    virtual IOReturn setAWDL_OOB_SEC_PAYLOAD_REQUEST(apple80211_awdl_af_sec_payload_request*) = 0; // slot 577 div=0xb382
    virtual IOReturn setLLW_PARAMS(apple80211_llw_params*) = 0; // slot 578 div=0x4f8a
    virtual IOReturn setTX_RATE(apple80211_tx_rate*) = 0; // slot 579 div=0x0e3d
    virtual IOReturn setP2P_COEX_PROTECTION(apple80211_p2p_coex_protection*) = 0; // slot 580 div=0x704b
    virtual IOReturn setPSF_DWELL(apple80211_awdl_psf_dwell_params*) = 0; // slot 581 div=0x6665
    virtual IOReturn setAWDL_CONFIG(apple80211_awdl_config_request*) = 0; // slot 582 div=0x6246
    virtual IOReturn setAWDL_RTG_PEER_STATS_CONFIG(apple80211_rtg_peer_stats_cfg*) = 0; // slot 583 div=0x0c4c
    virtual IOReturn setAGGRESSIVE_EDCA(apple80211_aggressive_edca*) = 0; // slot 584 div=0xc99e
};
static_assert(sizeof(IO80211AWDLProtocol) == 0x130, "IO80211AWDLProtocol size must match 26C62 arm64e");

