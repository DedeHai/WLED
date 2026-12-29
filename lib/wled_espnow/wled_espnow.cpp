/*
 * Lightweight ESP-NOW driver for WLED
 * by @dedehai (2026) licensed under EUPL 1.2 license
 * note: currently supports only broadcast sending
 */

#ifndef WLED_DISABLE_ESPNOW
#include "wled.h" // includes wled_espnow.h
#ifdef ARDUINO_ARCH_ESP32
  #include <esp_event.h>
  #include <esp_wifi.h>
  #ifdef WLED_USE_ETHERNET
    #include "wled_ethernet.h"
  #endif
#endif
namespace wled {

EspNow espNow;
//EspNowBroadcast espnowBroadcast; // note: EspNowBroadcast was added using AI with the goal of enabling porting the WLEDtubes usermod but I did not investigate if this is viable or useful so commented out for now

static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}; // static broadcast MAC

// =========================================================================
// 802.11 Action frame layout for ESP-NOW — used to walk backwards from the payload pointer to reach the wifi_pkt_rx_ctrl_t (which carries RSSI).
// Reference: https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/network/esp_now.html
typedef struct {
  uint16_t frame_head;
  uint16_t duration;
  uint8_t  destination_address[6];
  uint8_t  source_address[6];
  uint8_t  broadcast_address[6];
  uint16_t sequence_control;
  uint8_t  category_code;
  uint8_t  organization_identifier[3]; // 0x18fe34
  uint8_t  random_values[4];
  struct {
    uint8_t element_id;                 // 0xdd
    uint8_t length;
    uint8_t organization_identifier[3]; // 0x18fe34
    uint8_t type;                       // 4
    uint8_t version;
    uint8_t body[0];
  } vendor_specific_content;
} __attribute__((packed)) espnow_frame_format_t;

// =========================================================================
// Platform-specific SDK callbacks
// =========================================================================

#ifdef ARDUINO_ARCH_ESP32

// ----- ESP32 sent callback -----------------------------------------------
// In IDF 5.5: the first parameter became wifi_tx_info_t* which carries the destination address.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
static void _espnowSentCB(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  if (!info) return;
  const uint8_t *mac = info->des_addr;
  if (espNow._inFlight > 0) espNow._inFlight--;
  if (espNow._sentCB)
    espNow._sentCB(const_cast<uint8_t*>(mac), (uint8_t)status);
}
#else
static void _espnowSentCB(const uint8_t *mac, esp_now_send_status_t status) {
  if (espNow._inFlight > 0) espNow._inFlight--;
  if (espNow._sentCB)
    espNow._sentCB(const_cast<uint8_t*>(mac), (uint8_t)status);
}
#endif

// ----- ESP32 recv callback -----------------------------------------------
// In IDF 5.0: the first parameter became esp_now_recv_info_t* which carries the source address,
// destination address (useful to detectbroadcast) and the rx_ctrl struct with RSSI.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
static void _espnowRecvCB(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (!info || !data || len <= 0) return;
  const uint8_t *mac  = info->src_addr;
  // rx_ctrl is a pointer to wifi_pkt_rx_ctrl_t; cast to int8_t to get signed RSSI.
  int8_t rssi = (info->rx_ctrl) ? (int8_t)info->rx_ctrl->rssi : 0;
  // Broadcast when the destination address has all bits set.
  bool isBroadcast = (info->des_addr && memcmp(info->des_addr, BCAST, 6) == 0);

  //espnowBroadcast.dispatch(mac, data, (uint8_t)len, rssi); // broadcast is untested code
  if (espNow._rcvdCB)
    espNow._rcvdCB(const_cast<uint8_t*>(mac), const_cast<uint8_t*>(data), (uint8_t)len, (signed int)rssi, isBroadcast);
}
#else  // IDF < 5.0

static void _espnowRecvCB(const uint8_t *mac, const uint8_t *data, int len) {
  if (!mac || !data || len <= 0) return;
  // Walk back through the WiFi frame buffer to reach wifi_pkt_rx_ctrl_t to get RSSI. Reference: https://github.com/gmag11/QuickESPNow
  const espnow_frame_format_t *espnow_data = (const espnow_frame_format_t *)(data - sizeof(espnow_frame_format_t));
  const wifi_promiscuous_pkt_t *promiscuous_pkt = (const wifi_promiscuous_pkt_t *)(data - sizeof(wifi_pkt_rx_ctrl_t) - sizeof(espnow_frame_format_t));
  const wifi_pkt_rx_ctrl_t *rx_ctrl = &promiscuous_pkt->rx_ctrl;
  int8_t rssi = (int8_t)rx_ctrl->rssi;
  bool isBroadcast = (memcmp(espnow_data->destination_address, BCAST, 6) == 0);
  //espnowBroadcast.dispatch(mac, data, (uint8_t)len, rssi);
  if (espNow._rcvdCB)
    espNow._rcvdCB(const_cast<uint8_t*>(mac), const_cast<uint8_t*>(data), (uint8_t)len, (signed int)rssi, isBroadcast);
}

#endif // ESP_IDF_VERSION

#else  // ESP8266

// define wifi_pkt_rx_ctrl_t to match the hardware layout so we can extract RSSI
// https://github.com/espressif/ESP8266_RTOS_SDK/blob/master/components/esp8266/include/esp_wifi_types.h

typedef struct {
    signed rssi: 8;           /**< signal intensity of packet */
    unsigned rate: 4;         /**< data rate */
    unsigned is_group: 1;     /**< usually not used */
    unsigned : 1;             /**< reserve */
    unsigned sig_mode: 2;     /**< 0:is not 11n packet; 1:is 11n packet */
    unsigned legacy_length: 12; /**< Length of 11bg mode packet */
    unsigned damatch0: 1;     /**< usually not used */
    unsigned damatch1: 1;     /**< usually not used */
    unsigned bssidmatch0: 1;  /**< usually not used */
    unsigned bssidmatch1: 1;  /**< usually not used */
    unsigned mcs: 7;          /**< if is 11n packet, shows the modulation(range from 0 to 76) */
    unsigned cwb: 1;          /**< if is 11n packet, shows if is HT40 packet or not */
    unsigned HT_length: 16;   /**< Length of 11n mode packet */
    unsigned smoothing: 1;    /**< reserve */
    unsigned not_sounding: 1; /**< reserve */
    unsigned : 1;             /**< reserve */
    unsigned aggregation: 1;  /**< Aggregation */
    unsigned stbc: 2;         /**< STBC */
    unsigned fec_coding: 1;   /**< Flag is set for 11n packets which are LDPC */
    unsigned sgi: 1;          /**< SGI */
    unsigned rxend_state: 8;  /**< usually not used */
    unsigned ampdu_cnt: 8;    /**< ampdu cnt */
    unsigned channel: 4;      /**< which channel this packet in */
    unsigned : 4;             /**< reserve */
    signed noise_floor: 8;    /**< usually not used */
} wifi_pkt_rx_ctrl_t;

typedef struct {
    wifi_pkt_rx_ctrl_t rx_ctrl;
    uint8_t payload[0]; /* ieee80211 packet buff */
} wifi_promiscuous_pkt_t;


// ----- ESP8266 sent callback ---------------------------------------------
static void _espnowSentCB(uint8_t *mac, uint8_t status) {
  if (espNow._inFlight > 0) espNow._inFlight--;
  if (espNow._sentCB)
    espNow._sentCB(mac, status);
}

// ----- ESP8266 recv callback ---------------------------------------------
static void _espnowRecvCB(uint8_t *mac, uint8_t *data, uint8_t len) {
  if (!mac || !data || len == 0) return;
  // Walk back through the WiFi frame buffer to reach the rx control header to get RSSI.
  const espnow_frame_format_t *espnow_data = (const espnow_frame_format_t *)(data - sizeof(espnow_frame_format_t));
  bool isBroadcast = (memcmp(espnow_data->destination_address, BCAST, 6) == 0);
  const wifi_promiscuous_pkt_t *promiscuous_pkt = (const wifi_promiscuous_pkt_t *)(data - sizeof(wifi_pkt_rx_ctrl_t) - sizeof(espnow_frame_format_t));
  const wifi_pkt_rx_ctrl_t *rx_ctrl = &promiscuous_pkt->rx_ctrl;
  int8_t rssi = (int8_t)(rx_ctrl->rssi - 100); // ESP8266: raw RSSI is offset by ~+100 dBm vs actual signal strength
  //espnowBroadcast.dispatch(mac, data, len, rssi);
  if (espNow._rcvdCB)
    espNow._rcvdCB(mac, data, len, (signed int)rssi, isBroadcast);
}

#endif

static void startMesh(EspNowMesh *&mesh);

bool EspNow::begin(uint8_t channel, uint8_t iface) {
  if (_running) stop(); // clean up before re-init

#if defined(ARDUINO_ARCH_ESP32) && defined(WLED_USE_ETHERNET)
  // WiFi / ESP-NOW freezes the MCU if the ESP32 generates the clock for the Ethernet PHY, see #4703
  if (ethernetType != WLED_ETH_NONE && ethernetType < WLED_NUM_ETH_TYPES && ethernetBoards[ethernetType].eth_clk_mode != ETH_CLOCK_GPIO0_IN) {
    DEBUG_PRINTLN(F("ESP-NOW disabled: Ethernet PHY uses internal clock"));
    return false;
  }
#endif
  startMesh(_mesh); // before callbacks are registered

// note: channel must be 0-14 (14: used in Japan only), channel = 0 means "use current WiFi channel" (both on ESP8266 and ESP32, in AP and STA mode)
#ifdef ARDUINO_ARCH_ESP32
  if (esp_now_init() != ESP_OK) {
    DEBUG_PRINTLN(F("ESP-NOW esp_now_init() failed"));
    return false;
  }
  if (esp_now_register_recv_cb(_espnowRecvCB) != ESP_OK) {
    esp_now_deinit();
    return false;
  }
  if (esp_now_register_send_cb(_espnowSentCB) != ESP_OK) {
    esp_now_unregister_recv_cb();
    esp_now_deinit();
    return false;
  }
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BCAST, 6);
  peer.channel = channel;
  peer.ifidx   = (wifi_interface_t)iface;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    esp_now_unregister_recv_cb();
    esp_now_unregister_send_cb();
    esp_now_deinit();
    return false;
  }
  _running = true;
  return true;

#else  // ESP8266
  if (esp_now_init() != 0) {
    DEBUG_PRINTLN(F("ESP-NOW esp_now_init() failed"));
    return false;
  }
  esp_now_set_self_role(ESP_NOW_ROLE_COMBO); // TODO: found no official documentation on this... quickespnow uses ESP_NOW_ROLE_SLAVE in STA mode and ESP_NOW_ROLE_CONTROLLER in AP mode
  esp_now_register_recv_cb(_espnowRecvCB);
  esp_now_register_send_cb(_espnowSentCB);
  esp_now_add_peer(const_cast<uint8_t*>(BCAST), ESP_NOW_ROLE_COMBO, channel, nullptr, 0);
  _running = true;
  return true;
#endif
}

// STA mode: derives the channel from the current WiFi connection (channel 0 means "use current channel" for both ESP32 and ESP8266).
bool EspNow::begin() {
  return begin(0, WIFI_IF_STA);
}

void EspNow::stop() {
  if (!_running) return;
  _running = false;
  esp_now_unregister_recv_cb();
  esp_now_unregister_send_cb();
  _inFlight = 0; // reset after unregistering callbacks
  esp_now_del_peer(const_cast<uint8_t*>(BCAST));
  esp_now_deinit(); // esp_now_deinit() frees any pending TX buffers
}

uint8_t EspNow::send(const uint8_t * /*addr*/, const uint8_t *data, uint8_t len) {
  int err = 1; // default to error
  // addr is ignored — we only support broadcast.
  // len must be <= ESP_NOW_MAX_DATA_LEN (250 bytes).
  if (!_running) return err;
  // if the queue is full, wait for a queued message to be sent (a 250 byte frame takes 2.4ms)
  // note: delay and general approach might need some tweaking for real world use, based on burst tests sending 16 messages
  for (unsigned tries = 0; tries < 4 && err; tries++) {
    if (tries) delay(2);
    // ESP8266 SDK uses non-const uint8_t* parameters; const_cast is safe here.
    if (_inFlight < ESPNOW_MAX_INFLIGHT) err = esp_now_send(const_cast<uint8_t*>(BCAST), const_cast<uint8_t*>(data), len);
  }
  #ifdef ESP8266
  if (err == 0) {
    noInterrupts(); // workaround for unavailable atomic
    _inFlight++;
    interrupts();
  }
  #else
  if (err == ESP_OK) _inFlight++;
  #endif

  // TODO: should monitor somehow if sending fails repeatedly and do something about it
  return err;
}

#ifdef ARDUINO_ARCH_ESP32
void EspNow::setWiFiBandwidth(uint8_t iface, uint8_t bw) {
  esp_wifi_set_bandwidth((wifi_interface_t)iface, (wifi_bandwidth_t)bw);
}
#endif

// AI: below section was generated by an AI
// =========================================================================
// Group sync: keeps WLED nodes in sync over ESP-NOW, with or without WiFi
//
// Roles (tier): nodes connected to WiFi (2) and nodes with a client on their AP (1) have a fixed channel, all others (0) are free
// to change it. The best node (highest tier, then for WiFi: fewest hops, else: highest id) leads the group and sends beacons, the
// others relay them and stay on its channel. WiFi nodes are silent until a free node asks for help: the one with the best
// reception answers first, becomes the bridge between LAN and ESP-NOW and stays bridge while its direct followers renew the lease.
//
// Frames: PROBE  id 0: "any group here?" (seq: id of my leader, info: its tier), otherwise: "bridge <id>, I still need you"
//         REPLY  answer to a PROBE, same content as BEACON but not relayed
//         BEACON leader id, seq, hops and tier, relayed by all followers
//         MOVE   "group moves to channel <arg>", relayed on the old channel, then the node changes channel
//         SYNC   WLED notifier packet, relayed by all nodes. id+seq hold a hash of the payload. The payload contains timestamps so the
//                hash is unique, also if the same notification arrives by UDP or through more than one bridge
// Relays are delayed: the farthest node sends first, nodes that hear enough copies stay silent.
// =========================================================================

enum MsgType : uint8_t { MSG_PROBE = 1, MSG_REPLY, MSG_BEACON, MSG_MOVE, MSG_SYNC };
enum Tier : uint8_t { TIER_FREE = 0, TIER_AP_CLIENT, TIER_WIFI };

constexpr uint8_t  PROTOCOL_VERSION  = 2;
constexpr uint16_t DEFAULT_NET_ID    = 0x574C; // group of nodes without WiFi credentials and group name
constexpr size_t   MAX_FRAME         = 250;    // ESP-NOW v1.0 limit
constexpr size_t   MAX_SYNC_LEN      = 1472;   // same as UDP_IN_MAXSIZE
constexpr uint8_t  NUM_CHANNELS      = 13;
constexpr uint8_t  MAX_HOPS          = 40;
constexpr uint16_t MAX_SYNC_AGE      = 2000;   // ms, SYNC frames are not relayed any longer

constexpr uint32_t BEACON_MS         = 1500;
constexpr uint32_t LEADER_TIMEOUT_MS = 5500;
constexpr uint32_t BRIDGE_LEASE_MS   = 35000;
constexpr uint32_t BRIDGE_TRIAL_MS   = 6000;   // lease without a request, followers have to confirm it
constexpr uint32_t KEEPALIVE_MS      = 10000;
constexpr uint32_t PROBE_REPEAT_MS   = 20;     // second PROBE on the same channel
constexpr uint32_t PROBE_DWELL_MS    = 42;     // time to wait for a REPLY
constexpr uint32_t CONNECT_MS        = 6000;   // leave the radio to the WiFi driver this long after WiFi.begin()
constexpr uint32_t CONNECT_ASSOC_MS  = 17000;  // same if the AP accepted the connection but there is no IP yet
constexpr uint32_t MOVE_GAP_MS       = 25;     // between two MOVE frames, must be longer than MOVE_DWELL_MS
constexpr uint32_t MOVE_DWELL_MS     = 12;
constexpr uint32_t WIFI_SCAN_MS         = 1500;  // check one channel for a known WiFi network
constexpr uint32_t WIFI_SCAN_BRIDGED_MS = 15000;
constexpr int      WIFI_JOIN_RSSI       = -78;
constexpr int      WEAK_RSSI            = -86;   // prefer another bridge

#ifdef ESP8266
constexpr size_t RX_RING_SIZE = 1024; // must be a power of 2, a full frame needs 258 bytes
typedef volatile uint16_t RingIndex;
#else
constexpr size_t RX_RING_SIZE = 2048;
typedef std::atomic<uint16_t> RingIndex;
#endif

struct __attribute__((packed)) MeshHeader {
  uint8_t  magic[2];  // 'w','E'
  uint8_t  verType;   // bits 4-7: protocol version, 0-3: MsgType
  uint8_t  chanInfo;  // bits 0-3: channel this frame is sent on (rejects reception from adjacent channels), 4-7: tier or part number of SYNC
  uint16_t netId;
  uint16_t id;
  uint16_t seq;
  uint8_t  hop;       // SYNC: hop and arg contain the age in ms (12 bit) and the number of parts (upper 4 bit)
  uint8_t  arg;
};
static_assert(sizeof(MeshHeader) == 12, "MeshHeader must not have padding");
constexpr size_t MAX_CHUNK = MAX_FRAME - sizeof(MeshHeader);

struct Leader {
  uint8_t  tier, hop;
  uint16_t id, seq;
  // WiFi: closest bridge wins (all have the same channel), otherwise all nodes must agree on the same leader
  uint32_t rank() const {
    const uint32_t closeness = 255 - hop;
    return (uint32_t(tier) << 24) | (tier == TIER_WIFI ? closeness : (uint32_t(id) << 8) | closeness);
  }
};

struct RxInfo { uint8_t mac[6]; int8_t rssi; uint8_t len; };

struct EspNowMesh {
  uint64_t  heardNow, heardBefore; // bitmaps of recently heard nodes
  uint32_t  heardMs;
  uint32_t  now;                   // time of the current loop() call
  uint32_t  recent[32];            // ids of the last SYNC and MOVE messages
  uint32_t  connectMs, leaderMs, beaconMs, keepaliveMs, leaseMs, otherBridgeMs;
  uint32_t  stepMs, nextSweepMs, scanMs;
  uint32_t  replyMs, ctrlMs, syncMs, syncRxMs, syncId;
  uint8_t  *syncBuf;               // SYNC message that is received, waiting to be relayed or both
  RingIndex rxHead, rxTail;        // written by WiFi task / main loop
  uint16_t  syncCap, syncLen, syncAge;
  uint16_t  selfId, seq, lostId, lostSeq;
  Leader    leader;                // valid if following, id is 0 if not known yet
  MeshHeader ctrl;                 // BEACON or MOVE waiting to be sent
  uint8_t   ctrlLeft, ctrlHeard, syncHeard, syncParts;
  uint8_t   tier, homeCh, radioCh, movingTo;
  uint8_t   sweepLeft, sweepPos, sweepBackoff, scanPos, scanCh, joinFails, recentPos;
  volatile uint8_t newHomeCh;      // set by WiFi event if the router changes the channel
  bool      following, direct, leaderLost, bridge, connecting, reprobed, scanning, replyDue, syncDue;
  uint8_t   rxRing[RX_RING_SIZE];

  unsigned nodesInRange() const { return __builtin_popcountll(heardNow | heardBefore); } // estimate
  bool lonely() const { return !following && !(heardNow | heardBefore); }
  bool isAway() const { return radioCh != homeCh || (scanning && scanCh != homeCh); }     // temporarily on another channel
  bool hasBridge() const { return following && leader.tier == TIER_WIFI; }
  Leader self() const { return {tier, 0, selfId, seq}; }

  void updateRole();
  void receive();
  void onFrame(const RxInfo &rx, const uint8_t *data);
  void onProbe(const MeshHeader &h, int8_t rssi);
  void onBeacon(const MeshHeader &h, int8_t rssi);
  void onMove(const MeshHeader &h, int8_t rssi);
  void onSync(uint32_t id, unsigned part, unsigned parts, uint16_t age, const uint8_t *data, size_t len, int8_t rssi, bool legacy);
  void sendPending();
  void findGroup();
  void findWiFiAP();

  void noteNode(const uint8_t *mac);
  bool isNew(uint32_t id);
  unsigned relayDelay(int8_t rssi) const;
  bool reserveSync(size_t size);
  void tune(uint8_t ch);
  void probeNext();
  void sendProbe();
  void sendLeader(uint8_t type, const Leader &l);
  void sendSync(const uint8_t *payload, size_t len, uint32_t id, uint16_t age);
  void moveGroup(uint8_t toCh, uint8_t toTier);
};

// ---- helpers ------------------------------------------------------------

static uint32_t fnv1a(const uint8_t *data, size_t len) {
  uint32_t h = 2166136261UL;
  while (len--) h = (h ^ *data++) * 16777619UL;
  return h;
}

static uint16_t nameToNetId(const char *name) {
  const uint32_t h = fnv1a(reinterpret_cast<const uint8_t*>(name), strlen(name));
  return (h >> 16) ^ h;
}

static uint16_t ownNetId() {
  if (espNowNetName[0]) return nameToNetId(espNowNetName);
  if (!isWiFiConfigured()) return DEFAULT_NET_ID;
  return nameToNetId(multiWiFi[size_t(selectedWiFi) < multiWiFi.size() ? selectedWiFi : 0].clientSSID);
}

static bool isLinked(const uint8_t *mac) {
  char hex[13];
  formatHexBytes(mac, 6, hex);
  for (const auto &m : linked_remotes) if (strncasecmp(hex, m.data(), 12) == 0) return true;
  return false;
}

// members of the group: same group name or, if no name is set, any of the configured WiFi networks. Linked nodes are always accepted.
static bool isMember(const uint8_t *mac, uint16_t netId) {
  if (netId == ownNetId()) return true;
  if (!espNowNetName[0] && isWiFiConfigured()) for (const auto &w : multiWiFi) if (nameToNetId(w.clientSSID) == netId) return true;
  return isLinked(mac);
}

static bool isNewer(uint16_t seq, uint16_t ref) {
  const int16_t diff = seq - ref;
  return diff > 0 || diff < -64; // a large step back means the sender did restart
}

static uint32_t msgId(const MeshHeader &h) { return (uint32_t(h.id) << 16) | h.seq; }

static MeshHeader makeHeader(uint8_t type, uint8_t ch, uint8_t info, uint16_t id, uint16_t seq, uint8_t hop, uint8_t arg) {
  return {{'w', 'E'}, uint8_t((PROTOCOL_VERSION << 4) | type), uint8_t((info << 4) | (ch & 0x0F)), ownNetId(), id, seq, hop, arg};
}

static void sendHeader(const MeshHeader &h) { espNow.send(BCAST, reinterpret_cast<const uint8_t*>(&h), sizeof(h)); }

// ---- platform specific radio access -------------------------------------

#ifdef ARDUINO_ARCH_ESP32
static uint8_t apClientCount() {
  wifi_sta_list_t list = {};
  return (apActive && esp_wifi_ap_get_sta_list(&list) == ESP_OK) ? list.num : 0;
}

static uint8_t radioChannel(bool connected) {
  wifi_ap_record_t ap = {};
  if (connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.primary;
  uint8_t ch = 0;
  wifi_second_chan_t second;
  esp_wifi_get_channel(&ch, &second);
  return ch;
}

static bool isAssociated() { wifi_ap_record_t ap; return esp_wifi_sta_get_ap_info(&ap) == ESP_OK; }

static void setRadioChannel(uint8_t ch, bool stay) {
  esp_wifi_disconnect(); // the driver keeps scanning for the AP otherwise
  #ifdef SOC_WIFI_SUPPORT_5G
  wifi_band_mode_t band;
  if (esp_wifi_get_band_mode(&band) != ESP_OK || band != WIFI_BAND_MODE_2G_ONLY) esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY);
  #endif
  const bool ok = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE) == ESP_OK;
  if (apActive && (stay || !ok)) { // move our AP as well
    wifi_config_t cfg = {};
    if (esp_wifi_get_config(WIFI_IF_AP, &cfg) == ESP_OK && cfg.ap.channel != ch) {
      cfg.ap.channel = ch;
      esp_wifi_set_config(WIFI_IF_AP, &cfg);
    }
  }
}

// send one frame on another channel without leaving the WiFi network
static bool sendOffChannel(uint8_t ch, const MeshHeader &h) {
  #if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
  alignas(esp_now_switch_channel_t) uint8_t buf[sizeof(esp_now_switch_channel_t) + sizeof(h)] = {0};
  auto *req = reinterpret_cast<esp_now_switch_channel_t*>(buf);
  req->type         = WIFI_OFFCHAN_TX_REQ;
  req->channel      = ch;
  req->sec_channel  = WIFI_SECOND_CHAN_NONE;
  req->wait_time_ms = MOVE_DWELL_MS;
  req->data_len     = sizeof(h);
  memcpy(req->dest_mac, BCAST, 6);
  memcpy(req->data, &h, sizeof(h));
  return esp_now_switch_channel_tx(req) == ESP_OK;
  #else
  return true; // not supported, followers have to find the new channel on their own
  #endif
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
static void onHomeChannelChange(void *mesh, esp_event_base_t, int32_t, void *data) {
  static_cast<EspNowMesh*>(mesh)->newHomeCh = static_cast<const wifi_event_home_channel_change_t*>(data)->new_chan;
}
#endif

#else // ESP8266
static uint8_t apClientCount() { return apActive ? wifi_softap_get_station_num() : 0; }
static uint8_t radioChannel(bool) { return wifi_get_channel(); }
static bool isAssociated() { return false; }
static bool sendOffChannel(uint8_t, const MeshHeader &) { return true; } // not supported, followers have to find the new channel on their own

static void setRadioChannel(uint8_t ch, bool stay) {
  wifi_station_disconnect(); // the SDK keeps scanning for the AP otherwise
  struct softap_config cfg;
  if (stay && apActive && wifi_softap_get_config(&cfg) && cfg.channel != ch) {
    cfg.channel = ch;
    wifi_softap_set_config_current(&cfg);
  }
  wifi_set_channel(ch);
}
#endif

// ---- tools --------------------------------------------------------------

// estimate the number of nodes in range: each node sets one of 64 bits, bits are cleared after 8-16s
void EspNowMesh::noteNode(const uint8_t *mac) { heardNow |= 1ULL << ((mac[3] * 131U ^ mac[4] * 37U ^ mac[5]) & 63U); }

// returns true and remembers the id if this message was not seen before
bool EspNowMesh::isNew(uint32_t id) {
  for (uint32_t r : recent) if (r == id) return false;
  recent[recentPos++ % 32] = id;
  return true;
}

// 2-16ms in small groups, up to 100ms in crowds. Weak reception = far away = short delay
unsigned EspNowMesh::relayDelay(int8_t rssi) const {
  const unsigned span = max(nodesInRange(), 10U);
  return 2 + constrain(rssi + 94, 0, 50) * span / 50 + hw_random16(span / 2);
}

bool EspNowMesh::reserveSync(size_t size) {
  if (syncCap >= size) return true;
  d_free(syncBuf);
  syncBuf = static_cast<uint8_t*>(d_malloc(size));
  syncCap = syncBuf ? size : 0;
  return syncBuf;
}

void EspNowMesh::tune(uint8_t ch) {
  if (radioCh == ch) return;
  setRadioChannel(ch, ch == homeCh);
  radioCh = ch;
}

// go to the next channel of the sweep: 1, 6, 11, 3, 8, ...
void EspNowMesh::probeNext() {
  tune(1 + (sweepPos++ * 5) % NUM_CHANNELS);
  stepMs = now;
  reprobed = false;
  sendProbe();
}

// ask for a group, tells what we know already: only nodes that know a better leader answer
void EspNowMesh::sendProbe() {
  const Leader l = following ? leader : self();
  sendHeader(makeHeader(MSG_PROBE, radioCh, l.tier, 0, lonely() ? 0 : l.id, l.hop, 0));
}

void EspNowMesh::sendLeader(uint8_t type, const Leader &l) { sendHeader(makeHeader(type, radioCh, l.tier, l.id, l.seq, l.hop, 0)); }

void EspNowMesh::sendSync(const uint8_t *payload, size_t len, uint32_t id, uint16_t age) {
  const unsigned parts = (len + MAX_CHUNK - 1) / MAX_CHUNK;
  uint8_t frame[MAX_FRAME];
  for (unsigned part = 0; part < parts; part++) {
    const size_t chunk = min(len, MAX_CHUNK);
    const uint16_t ageParts = (parts << 12) | (age & 0x0FFF);
    const MeshHeader h = makeHeader(MSG_SYNC, radioCh, part, id >> 16, id, ageParts, ageParts >> 8);
    memcpy(frame, &h, sizeof(h));
    memcpy(frame + sizeof(h), payload, chunk);
    if (espNow.send(BCAST, frame, sizeof(h) + chunk)) return;
    payload += chunk;
    len -= chunk;
  }
}

// tell all nodes on our channel to move to another one. Free nodes follow after sending, see sendPending()
void EspNowMesh::moveGroup(uint8_t toCh, uint8_t toTier) {
  DEBUG_PRINTF_P(PSTR("ESP-NOW group moves from channel %u to %u\n"), homeCh, toCh);
  ctrl = makeHeader(MSG_MOVE, homeCh, toTier, selfId, ++seq, 0, toCh);
  isNew(msgId(ctrl));
  ctrlLeft  = 2;
  ctrlHeard = 0;
  ctrlMs    = now;
  sweepLeft = 0;
  if (tier == TIER_FREE) {
    movingTo = toCh;
    tune(homeCh);
  }
}

// ---- receive ------------------------------------------------------------

bool EspNow::enqueueRx(const uint8_t *mac, const uint8_t *data, uint8_t len, int8_t rssi) {
  EspNowMesh *m = _mesh;
  if (!m || !useESPNowSync || len > MAX_FRAME) return false;
  const bool isMesh = len >= sizeof(MeshHeader) && data[0] == 'w' && data[1] == 'E';
  if (!isMesh && !(len > 3 && data[0] == 'W')) return false; // 'W': sync packet of WLED 16 or older

  RxInfo rx;
  memcpy(rx.mac, mac, 6);
  rx.rssi = rssi;
  rx.len  = len;
  uint16_t head = m->rxHead;
  if (RX_RING_SIZE - uint16_t(head - m->rxTail) < sizeof(rx) + len) return true; // full, drop frame
  const uint8_t *src = reinterpret_cast<const uint8_t*>(&rx);
  for (size_t i = 0; i < sizeof(rx); i++) m->rxRing[head++ % RX_RING_SIZE] = src[i];
  for (size_t i = 0; i < len; i++)        m->rxRing[head++ % RX_RING_SIZE] = data[i];
  m->rxHead = head;
  return true;
}

void EspNowMesh::receive() {
  uint8_t data[MAX_FRAME];
  while (rxTail != rxHead) {
    uint16_t tail = rxTail;
    RxInfo rx;
    uint8_t *dst = reinterpret_cast<uint8_t*>(&rx);
    for (size_t i = 0; i < sizeof(rx); i++) dst[i]  = rxRing[tail++ % RX_RING_SIZE];
    for (size_t i = 0; i < rx.len; i++)     data[i] = rxRing[tail++ % RX_RING_SIZE];
    rxTail = tail;
    onFrame(rx, data);
  }
}

void EspNowMesh::onFrame(const RxInfo &rx, const uint8_t *data) {
  if (data[0] == 'W') { // old format: 'W', packet number, number of packets, data
    if (tier != TIER_WIFI && isLinked(rx.mac)) onSync(fnv1a(rx.mac, 6), data[1], data[2], 0, data + 3, rx.len - 3, rx.rssi, true);
    return;
  }
  MeshHeader h;
  memcpy(&h, data, sizeof(h));
  const uint8_t type = h.verType & 0x0F, ch = h.chanInfo & 0x0F;
  if ((h.verType >> 4) != PROTOCOL_VERSION || ch != radioCh || !isMember(rx.mac, h.netId)) return;
  if (ch == homeCh) noteNode(rx.mac);

  if (type == MSG_SYNC) onSync(msgId(h), h.chanInfo >> 4, h.arg >> 4, ((h.arg & 0x0F) << 8) | h.hop, data + sizeof(h), rx.len - sizeof(h), rx.rssi, false);
  else if (type == MSG_PROBE) onProbe(h, rx.rssi);
  else if (movingTo) {
    if (type == MSG_MOVE && msgId(h) == msgId(ctrl) && ++ctrlHeard >= 3) ctrlLeft = 0; // enough copies, no need to relay
  }
  else if (connecting) return; // currently not able to change channel
  else if (type == MSG_MOVE) onMove(h, rx.rssi);
  else if (type == MSG_BEACON || type == MSG_REPLY) onBeacon(h, rx.rssi);
}

void EspNowMesh::onProbe(const MeshHeader &h, int8_t rssi) {
  if (h.id) { // lease renewal for a bridge, one per group is enough
    if (h.id == selfId) leaseMs = now;
    else if (following && h.id == leader.id) keepaliveMs = now;
    return;
  }
  if (connecting || movingTo || radioCh != homeCh || (following && !leader.id)) return;
  const Leader asking = {uint8_t(h.chanInfo >> 4), h.hop, h.seq, 0};
  const Leader mine = following ? leader : self();
  if (h.seq && (h.seq == mine.id || mine.rank() <= asking.rank() || (mine.tier == TIER_WIFI && asking.tier == TIER_WIFI))) return;
  // the node with the best reception answers first, a bridge is preferred
  const uint32_t at = now + 17 - constrain(rssi + 95, 0, 30) / 2 - bridge;
  if (!replyDue || int32_t(at - replyMs) < 0) replyMs = at;
  replyDue = true;
}

void EspNowMesh::onBeacon(const MeshHeader &h, int8_t rssi) {
  const bool isReply = (h.verType & 0x0F) == MSG_REPLY;
  const uint8_t ch = h.chanInfo & 0x0F;
  const uint8_t distance = h.hop ? min(h.hop, MAX_HOPS) + 1 : rssi < WEAK_RSSI ? 2 : 1;
  const Leader cand = {uint8_t(h.chanInfo >> 4), distance, h.id, h.seq};
  if (cand.id == selfId || ch < 1 || ch > NUM_CHANNELS) return;

  if (tier != TIER_FREE) {
    if (tier == TIER_WIFI && cand.tier == TIER_WIFI && h.hop == 0) { // another bridge
      otherBridgeMs = now;
      if (isReply) replyDue = false;
    }
    return;
  }

  if (!isReply && ctrlLeft && msgId(ctrl) == msgId(h) && ++ctrlHeard >= 2) ctrlLeft = 0; // enough copies, no need to relay
  const uint32_t current = following ? leader.rank() : self().rank();
  if (isReply && cand.rank() >= current) replyDue = false;

  if (following && cand.id == leader.id && cand.tier == leader.tier) {
    if (!isNewer(cand.seq, leader.seq)) return;
  } else {
    if (cand.id == lostId && !isNewer(cand.seq, lostSeq)) return; // a node that did not notice yet that this leader is gone
    if (cand.rank() <= current) {
      if (sweepLeft && lonely()) { // found a group that we should lead: join its channel
        homeCh    = ch;
        sweepLeft = 0;
        beaconMs  = now - BEACON_MS;
      }
      return;
    }
    if (ch != homeCh && !lonely()) { // better leader on another channel: bring the group along
      moveGroup(ch, cand.tier);
      return;
    }
    DEBUG_PRINTF_P(PSTR("ESP-NOW following %04X tier %u hop %u on channel %u\n"), cand.id, cand.tier, cand.hop, ch);
    keepaliveMs = now - KEEPALIVE_MS; // tell the bridge soon
  }
  following  = true;
  direct     = h.hop == 0;
  leaderLost = false;
  leader     = cand;
  leaderMs   = now;
  homeCh     = ch;
  sweepLeft  = 0;
  sweepBackoff = 0;
  if (isReply || cand.hop >= MAX_HOPS) return;
  ctrl      = h;
  ctrl.hop  = cand.hop;
  ctrlLeft  = 1;
  ctrlHeard = 0;
  ctrlMs    = now + relayDelay(rssi);
}

void EspNowMesh::onMove(const MeshHeader &h, int8_t rssi) {
  if (tier != TIER_FREE || radioCh != homeCh || h.arg < 1 || h.arg > NUM_CHANNELS) return;
  if (!isNew(msgId(h))) return;
  if (following && (h.chanInfo >> 4) < leader.tier) return; // our leader is better
  ctrl      = h;
  ctrl.hop++;
  ctrlLeft  = h.hop < MAX_HOPS;
  ctrlHeard = 0;
  ctrlMs    = now + relayDelay(rssi) / 2;
  movingTo  = h.arg;
}

// legacy: id is only used to assign parts to a message
void EspNowMesh::onSync(uint32_t id, unsigned part, unsigned parts, uint16_t age, const uint8_t *data, size_t len, int8_t rssi, bool legacy) {
  if (syncDue && id == syncId) { // a copy of the message we want to relay
    if (part == 0 && ++syncHeard >= 2) syncDue = false;
    return;
  }
  if (!legacy) for (uint32_t r : recent) if (r == id) return;
  if (part == 0) {
    syncDue   = false; // a message that is still waiting is outdated
    syncId    = id;
    syncLen   = 0;
    syncParts = 0;
    syncAge   = age;
    if (!reserveSync(parts > 1 ? min(parts * MAX_FRAME, MAX_SYNC_LEN) : MAX_FRAME)) return;
  }
  if (id != syncId || part != syncParts || syncLen + len > syncCap) return;
  memcpy(syncBuf + syncLen, data, len);
  syncLen += len;
  if (++syncParts < parts) return;
  syncParts = 0xFF;

  const uint32_t hash = fnv1a(syncBuf, syncLen);
  if ((!legacy && hash != id) || syncLen < 41 || syncBuf[0] != 0 || (syncBuf[11] > 10 && 41 + syncBuf[39] * syncBuf[40] > syncLen) || !isNew(hash)) return;
  if (espNow._syncCB) espNow._syncCB(syncBuf, syncLen, age);

  if (tier == TIER_WIFI) {
    if (udpConnected && (bridge || now - otherBridgeMs > 4000)) { // to LAN, all nodes if there is no bridge yet
      const IPAddress broadcastIp = ~uint32_t(WLEDNetwork.subnetMask()) | uint32_t(WLEDNetwork.gatewayIP());
      notifierUdp.beginPacket(broadcastIp, udpPort);
      notifierUdp.write(syncBuf, syncLen);
      notifierUdp.endPacket();
    }
  }
  if ((tier != TIER_WIFI || bridge) && !isAway() && !connecting && age < MAX_SYNC_AGE) {
    syncDue   = true;
    syncId    = hash;
    syncHeard = 0;
    syncRxMs  = now;
    syncMs    = now + relayDelay(rssi);
  }
}

// ---- main loop ----------------------------------------------------------

// find out who controls the channel of the radio
void EspNowMesh::updateRole() {
  const uint8_t oldTier = tier;
  const bool wasConnecting = connecting;
  const bool connected = WiFi.status() == WL_CONNECTED;
  tier = connected ? TIER_WIFI : apClientCount() ? TIER_AP_CLIENT : TIER_FREE;
  connecting = tier == TIER_FREE && isWiFiConfigured() && now - connectMs < CONNECT_ASSOC_MS && (now - connectMs < CONNECT_MS || isAssociated());

  if (now - heardMs >= 8000) {
    heardBefore = heardNow;
    heardNow    = 0;
    heardMs     = now;
  }
  if (bridge && ((tier != TIER_WIFI && !connecting) || now - leaseMs >= BRIDGE_LEASE_MS)) bridge = false;

  if (tier == TIER_FREE) {
    radioCh   = radioChannel(false);
    newHomeCh = 0;
    if (wasConnecting && !connecting) { // gave up: listen for a while before searching
      if (joinFails < 9) joinFails++;
      nextSweepMs = now + 100 + hw_random16(900);
      scanMs = now;
    } else if (oldTier != TIER_FREE) nextSweepMs = now + hw_random16(500);
    return;
  }

  uint8_t ch = homeCh;
  #ifdef ARDUINO_ARCH_ESP32
  if (oldTier != tier) // later changes are reported by event, the current channel can be wrong during a scan or while sending off-channel
  #endif
    ch = radioChannel(connected);
  if (newHomeCh) ch = newHomeCh;
  newHomeCh = 0;
  if (connected) joinFails = 0;
  if (ch < 1 || ch > NUM_CHANNELS) { // 5GHz: only LAN sync
    radioCh = 0;
    bridge  = false;
    return;
  }

  // a new WiFi node or AP takes its old group along, except if the group has another bridge
  const bool hasPeers = bridge || (oldTier != tier && !lonely() && !hasBridge());
  following = scanning = false;
  sweepLeft = movingTo = 0;
  if (hasPeers && ch != homeCh) moveGroup(ch, tier);
  if (hasPeers && !bridge && connected) { // stay in contact with the nodes we knew before
    bridge  = true;
    leaseMs = now - (BRIDGE_LEASE_MS - BRIDGE_TRIAL_MS);
  }
  homeCh = radioCh = ch;
  if ((bridge || tier == TIER_AP_CLIENT) && now - beaconMs >= BEACON_MS) {
    beaconMs = now;
    seq++;
    sendLeader(MSG_BEACON, self());
  }
}

// send delayed messages
void EspNowMesh::sendPending() {
  if (isAway()) return;
  if (replyDue && int32_t(now - replyMs) >= 0) {
    replyDue = false;
    if (tier == TIER_WIFI) {
      bridge  = true;
      leaseMs = now;
    }
    if (!following) seq++;
    sendLeader(MSG_REPLY, following ? leader : self());
  }

  if (ctrlLeft && int32_t(now - ctrlMs) >= 0) {
    ctrlMs = now + (movingTo ? 5 : MOVE_GAP_MS);
    if (tier == TIER_FREE || (ctrl.verType & 0x0F) != MSG_MOVE) {
      sendHeader(ctrl);
      ctrlLeft--;
    } else if (sendOffChannel(ctrl.chanInfo & 0x0F, ctrl)) ctrlLeft--;
    else if (++ctrlHeard >= 8) ctrlLeft = 0; // WiFi is busy, do not try forever
  }
  if (movingTo && !ctrlLeft && (espNow._inFlight == 0 || int32_t(now - ctrlMs) > 20)) { // MOVE is sent: follow
    homeCh    = movingTo;
    movingTo  = 0;
    leader    = {uint8_t(ctrl.chanInfo >> 4), 254, 0, 0}; // accept any leader of this tier on the new channel
    following = true;
    leaderMs  = now;
    scanPos   = 0; // if a WiFi node called us, its AP is on this channel: check soon
    scanMs    = now - WIFI_SCAN_BRIDGED_MS + hw_random16(3000);
    tune(homeCh);
  }

  if (syncDue && int32_t(now - syncMs) >= 0) {
    syncDue = false;
    sendSync(syncBuf, syncLen, syncId, syncAge + (now - syncRxMs) + 2); // 2ms: transmission time
  }
}

// free nodes: follow a leader or look for one
void EspNowMesh::findGroup() {
  if (following && now - leaderMs > LEADER_TIMEOUT_MS) {
    DEBUG_PRINTLN(F("ESP-NOW leader lost"));
    following  = false;
    leaderLost = true;
    lostId     = leader.id;
    lostSeq    = leader.seq;
    // the group agrees on a new leader first, search only if there is no answer. Spread the messages of large groups
    const uint32_t delayMs = hw_random16(100 + nodesInRange() * 16);
    beaconMs    = now - BEACON_MS + delayMs;
    nextSweepMs = now + 100 + nodesInRange() * 16 + delayMs;
  }

  if (sweepLeft) {
    const uint32_t elapsed = now - stepMs;
    if (elapsed >= PROBE_DWELL_MS) {
      if (--sweepLeft) probeNext();
    } else if (elapsed >= PROBE_REPEAT_MS && !reprobed) {
      reprobed = true;
      sendProbe();
    }
    if (sweepLeft) return;
  }
  tune(homeCh);

  if (!following && now - beaconMs >= BEACON_MS) {
    beaconMs = now;
    seq++;
    sendLeader(MSG_BEACON, self());
  }

  if (hasBridge()) {
    if (direct && now - keepaliveMs >= KEEPALIVE_MS + (selfId & 0x3FF)) {
      keepaliveMs = now;
      sendLeader(MSG_PROBE, leader); // renew the lease
    }
  } else if (int32_t(now - nextSweepMs) >= 0 && !syncDue) {
    // a single node checks all channels, a group shares the work: about two channels per second in total
    const bool all = lonely() || leaderLost;
    leaderLost = false;
    nextSweepMs = now + hw_random16(500) + (all ? 4000U << sweepBackoff : 500U * (1 + nodesInRange()));
    if (all && sweepBackoff < 3) sweepBackoff++;
    sweepLeft = all ? NUM_CHANNELS : 1;
    probeNext();
    return;
  }
  findWiFiAP();
}

// free nodes with WiFi credentials: check one channel at a time for a known network, reconnect if there is one
void EspNowMesh::findWiFiAP() {
  if (!isWiFiConfigured()) return;
  const unsigned fails = joinFails ? joinFails - 1 : 0; // the first attempt fails always if a node is out of range
  if (scanning) {
    const int found = WiFi.scanComplete();
    if (found == WIFI_SCAN_RUNNING && now - scanMs < 3000) return;
    scanning = false;
    setRadioChannel(homeCh, false);
    for (int i = 0; i < found; i++) for (const auto &w : multiWiFi) {
      if (WiFi.RSSI(i) > WIFI_JOIN_RSSI + int(min(fails * 3, 12U)) && strncmp(WiFi.SSID(i).c_str(), w.clientSSID, 32) == 0) {
        forceReconnect = true;
        return;
      }
    }
    if (multiWiFi.size() == 1) WiFi.scanDelete(); // do not show it in the UI. handleConnection() needs a result if there is more than one network
    return;
  }

  if (now - scanMs < ((hasBridge() ? WIFI_SCAN_BRIDGED_MS : WIFI_SCAN_MS) << min(fails, 5U)) + (selfId & 0x1FF)) return;
  scanMs = now;
  scanPos++;
  scanCh = homeCh; // check this one more often: no interruption and most likely the channel of the AP
  if (scanPos % (hasBridge() ? 4 : 2) == 0) scanCh = 1 + (scanPos / 2 * 5 + selfId) % NUM_CHANNELS;
  #ifdef SOC_WIFI_SUPPORT_5G
  if (scanPos % 32 == 0 && wifiBandMode != WIFI_BAND_MODE_2G_ONLY) { // takes about 2s
    esp_wifi_set_band_mode((wifi_band_mode_t)wifiBandMode);
    scanCh = 0;
  }
  #endif
  const char *ssid = multiWiFi.size() == 1 ? multiWiFi[0].clientSSID : nullptr;
  #ifdef ESP8266
  scanning = WiFi.scanNetworks(true, true, scanCh, reinterpret_cast<uint8_t*>(const_cast<char*>(ssid))) == WIFI_SCAN_RUNNING;
  #else
  scanning = WiFi.scanNetworks(true, true, false, 50, scanCh, ssid) == WIFI_SCAN_RUNNING;
  #endif
}

static void startMesh(EspNowMesh *&mesh) {
  if (!useESPNowSync) return;
  if (!mesh) {
    EspNowMesh *m = static_cast<EspNowMesh*>(d_malloc(sizeof(EspNowMesh)));
    if (!m) return;
    memset((void*)m, 0, sizeof(EspNowMesh));
    uint8_t mac[6];
    #ifdef ESP8266
    wifi_get_macaddr(STATION_IF, mac);
    #else
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    #if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
    esp_event_handler_instance_t instance;
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_HOME_CHANNEL_CHANGE, onHomeChannelChange, m, &instance);
    #endif
    #endif
    m->selfId = max((mac[4] << 8) | mac[5], 1);
    m->seq    = hw_random16(); // a restarted node must not repeat old numbers
    m->homeCh = constrain(int(apChannel), 1, int(NUM_CHANNELS));
    m->sweepPos = m->selfId;   // nodes of a group check different channels
    std::atomic_thread_fence(std::memory_order_release); // WiFi task must not see an incomplete object
    mesh = m;
  }
  // WiFi (re)starts
  mesh->connectMs = millis();
  mesh->sweepLeft = mesh->movingTo = mesh->ctrlLeft = 0;
  mesh->scanning  = mesh->replyDue = mesh->syncDue = false;
  mesh->nextSweepMs = mesh->connectMs + 300 + hw_random16(900); // avoid that all nodes search at the same time after power on
}

void EspNow::loop() {
  if (!_running || !useESPNowSync) return;
  if (!_mesh) startMesh(_mesh);
  EspNowMesh *m = _mesh;
  if (!m) return;
  m->now = millis();
  m->updateRole();
  m->receive();
  m->sendPending();
  if (m->tier == TIER_FREE && !m->connecting && !m->movingTo) {
    if (m->scanning) m->findWiFiAP();
    else m->findGroup();
  }
}

void EspNow::sendSync(const uint8_t *payload, size_t len) {
  EspNowMesh *m = _mesh;
  if (!m || !_running || !useESPNowSync || len > MAX_SYNC_LEN) return;
  const uint32_t id = fnv1a(payload, len);
  m->isNew(id);
  if (m->tier == TIER_WIFI && !m->bridge) return; // nobody is listening
  if (!m->isAway()) m->sendSync(payload, len, id, 0);
  else if (m->reserveSync(max(len, MAX_FRAME))) { // currently on another channel: send after return
    memcpy(m->syncBuf, payload, len);
    m->syncLen = len;
    m->syncId  = id;
    m->syncAge = m->syncHeard = 0;
    m->syncMs  = m->syncRxMs = millis();
    m->syncDue = true;
  }
}

bool EspNow::onUdpSync(const uint8_t *payload, size_t len) {
  EspNowMesh *m = _mesh;
  if (!m || !_running || !useESPNowSync || len < 41) return true;
  if (payload[11] > 10) len = min(len, size_t(41 + payload[39] * payload[40])); // remove unused segments
  const uint32_t id = fnv1a(payload, len);
  if (!m->isNew(id)) return false;
  if (m->bridge) m->sendSync(payload, len, id, 0);
  return true;
}

bool EspNow::shouldHoldoffReconnect() const { return _running && useESPNowSync && _mesh && !_mesh->connecting; }

uint8_t EspNow::groupChannel(uint8_t fallback) const { return useESPNowSync && _mesh && _mesh->following ? _mesh->homeCh : fallback; }
// AI: end

/*
// start AI code, unreviewed, untested
// =========================================================================
// EspNowBroadcast — implementation
// =========================================================================

bool EspNowBroadcast::send(const uint8_t *msg, size_t len) {
  if (len > 250) return false; // ESP-NOW max payload
  return espNow.send(BCAST, msg, (uint8_t)len) == 0;
}

EspNowBroadcast::STATE EspNowBroadcast::getState() const {
  switch (statusESPNow) {
    case ESP_NOW_STATE_ON:    return STARTED;
    case ESP_NOW_STATE_UNINIT: // fall through
    case ESP_NOW_STATE_ERROR:
    default:                  return STOPPED;
  }
}

bool EspNowBroadcast::registerCallback(receive_callback_t cb) {
  for (size_t i = 0; i < WLED_ESPNOW_MAX_REGISTERED_CALLBACKS - 1; i++) {
    if (_callbacks[i] == cb)   return true;  // already registered
    if (_callbacks[i] == nullptr) {
      _callbacks[i] = cb;
      return true;
    }
  }
  return false; // array full
}

bool EspNowBroadcast::removeCallback(receive_callback_t cb) {
  size_t found = WLED_ESPNOW_MAX_REGISTERED_CALLBACKS;
  for (size_t i = 0; i < WLED_ESPNOW_MAX_REGISTERED_CALLBACKS - 1; i++) {
    if (_callbacks[i] == cb) { found = i; break; }
  }
  if (found == WLED_ESPNOW_MAX_REGISTERED_CALLBACKS) return false;
  // Shift remaining entries left to close the gap.
  for (size_t i = found; i < WLED_ESPNOW_MAX_REGISTERED_CALLBACKS - 1; i++)
    _callbacks[i] = _callbacks[i + 1];
  _callbacks[WLED_ESPNOW_MAX_REGISTERED_CALLBACKS - 1] = nullptr;
  return true;
}

EspNowBroadcast::receive_filter_t
EspNowBroadcast::registerFilter(receive_filter_t filter) {
  receive_filter_t old = _filter;
  _filter = filter;
  return old;
}

void EspNowBroadcast::dispatch(const uint8_t *mac, const uint8_t *data,
                                   uint8_t len, int8_t rssi) {
  if (_filter && !_filter(mac, data, len, rssi)) return;
  for (size_t i = 0; i < WLED_ESPNOW_MAX_REGISTERED_CALLBACKS - 1; i++) {
    if (_callbacks[i]) _callbacks[i](mac, data, len, rssi);
  }
}
// end AI code, unreviewed, untested
*/

} // namespace wled

#endif // WLED_DISABLE_ESPNOW
