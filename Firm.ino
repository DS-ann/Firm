/*
  ESP32 NodeMCU-32S Wi-Fi Repeater + Web Setup Dashboard

  Target:
    - Classic ESP32-WROOM-32 / NodeMCU-32S
    - Espressif Arduino-ESP32 core 4.0.0 (ESP-IDF 6.1.1)

  Dashboard:
    http://192.168.77.1/
    http://esprepeater.com/  (local alias while connected to the ESP32 AP)
    http://esprepeater.local/ (mDNS; client support varies)

  Features:
    - AP + STA mode; AP remains available while changing upstream Wi-Fi
    - Asynchronous Wi-Fi scan and dashboard network picker
    - Password dialog and persistent credentials in ESP32 NVS via Preferences
    - Automatic reconnect with exponential backoff
    - Captive-portal detection for common mobile/desktop OSes
    - DNS proxy: local portal aliases are redirected to the ESP32; other DNS
      questions are forwarded upstream after the STA connects
    - Live status and RAM-based event log
    - Module-appropriate maximum TX request (19.5 dBm)
    - Wi-Fi power save disabled; AP uses 20 MHz for range/stability
    - AP channel aligned to the selected upstream network before STA join
    - Dashboard polling recovers after a brief channel-change disconnect
    - No Serial output

  Important:
    - Classic ESP32 is 2.4 GHz only. Select a 2.4 GHz phone hotspot/router.
    - Requires Arduino-ESP32 core 4.0.0 or newer; NAT uses WiFi.AP.enableNAPT().
    - Captive portal pop-up behavior depends on the phone OS. If no pop-up
      appears, open http://192.168.77.1/ manually.
    - esprepeater.com is a local DNS alias, not a registered public website.
      Use HTTP, not HTTPS, for this local dashboard.
*/

#include <WiFi.h>
#include <WebServer.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <esp_netif.h>
#include <dhcpserver/dhcpserver.h>
#include <ESPmDNS.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <string.h>

#if defined(__has_include)
  #if __has_include(<esp_arduino_version.h>)
    #include <esp_arduino_version.h>
  #endif
#endif

#if !defined(ESP_ARDUINO_VERSION_MAJOR) || (ESP_ARDUINO_VERSION_MAJOR < 4)
  #error "This sketch requires Espressif Arduino-ESP32 core 4.0.0 or newer."
#endif

// -----------------------------------------------------------------------------
// USER CONFIGURATION
// -----------------------------------------------------------------------------

static const char *AP_SSID = "ESP32-Repeater";
static const char *AP_PASSWORD = "12345678";  // At least 8 characters

static const IPAddress AP_IP(192, 168, 77, 1);
static const IPAddress AP_GATEWAY(192, 168, 77, 1);
static const IPAddress AP_SUBNET(255, 255, 255, 0);

static const char *MDNS_HOST = "esprepeater";
static const char *LOCAL_DOMAIN_1 = "esprepeater.com";
static const char *LOCAL_DOMAIN_2 = "www.esprepeater.com";

static const uint8_t AP_CHANNEL = 1;
static const uint8_t AP_MAX_CLIENTS = 4;
static const uint32_t CONNECT_TIMEOUT_BEFORE_RETRY_MS = 20000UL;
static const uint32_t MAX_RETRY_DELAY_MS = 60000UL;
static const uint32_t STATUS_INTERVAL_MS = 1000UL;

// Classic ESP32 maximum requested Wi-Fi transmit power.
static const wifi_power_t REQUESTED_TX_POWER = WIFI_POWER_19_5dBm; // Appropriate peak request for ESP32-WROOM-32

// -----------------------------------------------------------------------------
// CREDENTIAL CACHE
// -----------------------------------------------------------------------------

struct SavedWiFiCredentials {
  char ssid[33];
  char password[65];
  uint8_t channel;  // Preferred upstream channel (1-13); 0 means unknown
};

SavedWiFiCredentials savedCredentials;
Preferences preferences;
bool preferencesReady = false;
bool haveCredentials = false;

// -----------------------------------------------------------------------------
// GLOBAL SERVICES / STATE
// -----------------------------------------------------------------------------

WebServer server(80);
WiFiUDP dnsListener;
WiFiUDP dnsForwarder;

bool dnsProxyStarted = false;
bool portalMode = true;

static const uint8_t DNS_PENDING_MAX = 12;
struct PendingDnsRequest {
  bool used;
  IPAddress clientIP;
  uint16_t clientPort;
  uint16_t originalId;
  uint16_t forwardedId;
  IPAddress resolver;
  uint32_t sentAt;
};
PendingDnsRequest pendingDns[DNS_PENDING_MAX];
uint16_t nextForwardDnsId = 0x4A31;

bool upstreamWasConnected = false;
bool hasEverConnected = false;
bool natActive = false;
bool scanInProgress = false;
bool mdnsStarted = false;


uint8_t previousAPClientCount = 0;
uint8_t currentAPChannel = AP_CHANNEL;

// Connection requests are applied after the HTTP response has been sent.
// A channel change can briefly interrupt the phone's connection to the AP.
bool pendingConnection = false;
String pendingSSID;
String pendingPassword;
uint8_t pendingChannel = 0;
uint32_t pendingConnectionAt = 0;

// A selected network is only written to NVS after STA receives an IP address.
// Until then its credentials live in RAM so a bad password cannot overwrite a
// previously working saved network.
enum ConnectionDialogState : uint8_t {
  CONNECT_DIALOG_IDLE = 0,
  CONNECT_DIALOG_CONNECTING,
  CONNECT_DIALOG_RECONNECTING,
  CONNECT_DIALOG_WRONG_PASSWORD,
  CONNECT_DIALOG_CONNECTED
};
ConnectionDialogState connectionDialogState = CONNECT_DIALOG_IDLE;
bool candidateConnectionActive = false;
String candidateSSID;
String candidatePassword;
uint8_t candidateChannel = 0;
uint8_t candidateLastDisconnectReason = 0;
uint8_t candidateHandshakeTimeouts = 0;
uint8_t candidateRetryCount = 0;
uint32_t candidateJoinStarted = 0;
uint32_t candidateRetryAt = 0;
uint32_t candidateRetryDelayMs = 4000UL;

uint32_t bootMillis = 0;
uint32_t lastReconnectAttempt = 0;
uint32_t retryDelayMs = CONNECT_TIMEOUT_BEFORE_RETRY_MS;
uint32_t lastStatusCheck = 0;
uint32_t reconnectAttempts = 0;

// Wi-Fi callbacks run on a system task. They only set flags here; all String
// allocation, logging, HTTP work and reconnect operations happen in loop().
static portMUX_TYPE wifiEventMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t pendingWiFiEvents = 0;
volatile uint8_t pendingDisconnectReason = 0;
static const uint32_t EVT_STA_CONNECTED = 1UL << 0;
static const uint32_t EVT_STA_GOT_IP = 1UL << 1;
static const uint32_t EVT_STA_DISCONNECTED = 1UL << 2;
static const uint32_t EVT_AP_CLIENT_CONNECTED = 1UL << 3;
static const uint32_t EVT_AP_CLIENT_DISCONNECTED = 1UL << 4;

void onWiFiEvent(arduino_event_t *event) {
  if (event == NULL) return;
  uint32_t flag = 0;
  uint8_t reason = 0;
  switch (event->event_id) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      flag = EVT_STA_CONNECTED;
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      flag = EVT_STA_GOT_IP;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      flag = EVT_STA_DISCONNECTED;
      reason = event->event_info.wifi_sta_disconnected.reason;
      break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      flag = EVT_AP_CLIENT_CONNECTED;
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      flag = EVT_AP_CLIENT_DISCONNECTED;
      break;
    default:
      break;
  }
  if (flag) {
    portENTER_CRITICAL(&wifiEventMux);
    pendingWiFiEvents |= flag;
    if (flag == EVT_STA_DISCONNECTED) pendingDisconnectReason = reason;
    portEXIT_CRITICAL(&wifiEventMux);
  }
}

String selectedSSID;
String lastConnectedSSID;
uint8_t selectedChannel = 0;

// Event log ring buffer.
static const uint8_t LOG_CAPACITY = 32;
String eventLog[LOG_CAPACITY];
uint8_t logHead = 0;
uint8_t logCount = 0;

// -----------------------------------------------------------------------------
// LOGGING (NO SERIAL OUTPUT)
// -----------------------------------------------------------------------------

void addLog(const String &message) {
  const uint32_t seconds = millis() / 1000UL;
  char stamp[20];
  snprintf(stamp, sizeof(stamp), "%02lu:%02lu:%02lu",
           (unsigned long)((seconds / 3600UL) % 100UL),
           (unsigned long)((seconds / 60UL) % 60UL),
           (unsigned long)(seconds % 60UL));

  eventLog[logHead] = String(stamp) + "  " + message;
  logHead = (uint8_t)((logHead + 1U) % LOG_CAPACITY);
  if (logCount < LOG_CAPACITY) logCount++;
}

String jsonEscape(const String &value) {
  String out;
  out.reserve(value.length() + 12);
  for (size_t i = 0; i < value.length(); i++) {
    const uint8_t c = (uint8_t)value[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\b') out += "\\b";
    else if (c == '\f') out += "\\f";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c >= 0x20) out += (char)c;
  }
  return out;
}

// -----------------------------------------------------------------------------
// NVS CREDENTIAL STORAGE (Preferences)
// -----------------------------------------------------------------------------

bool loadSavedCredentials() {
  preferencesReady = preferences.begin("esp-repeater", false);
  if (!preferencesReady) {
    addLog("NVS credential storage unavailable");
    return false;
  }

  String ssid = preferences.getString("ssid", "");
  String password = preferences.getString("password", "");
  uint8_t channel = preferences.getUChar("channel", 0);

  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) {
    haveCredentials = false;
    return false;
  }

  memset(&savedCredentials, 0, sizeof(savedCredentials));
  ssid.toCharArray(savedCredentials.ssid, sizeof(savedCredentials.ssid));
  password.toCharArray(savedCredentials.password, sizeof(savedCredentials.password));
  savedCredentials.channel = (channel >= 1 && channel <= 13) ? channel : 0;
  selectedSSID = ssid;
  selectedChannel = savedCredentials.channel;
  haveCredentials = true;
  addLog("Saved upstream network loaded from NVS");
  return true;
}

bool saveCredentials(const String &ssid, const String &password, uint8_t channel) {
  if (!preferencesReady || ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) {
    return false;
  }

  const size_t ssidWritten = preferences.putString("ssid", ssid);
  const size_t passWritten = preferences.putString("password", password);
  const size_t channelWritten = preferences.putUChar("channel", (channel >= 1 && channel <= 13) ? channel : 0);
  if (ssidWritten != ssid.length() || passWritten != password.length() || channelWritten != 1) {
    return false;
  }

  memset(&savedCredentials, 0, sizeof(savedCredentials));
  ssid.toCharArray(savedCredentials.ssid, sizeof(savedCredentials.ssid));
  password.toCharArray(savedCredentials.password, sizeof(savedCredentials.password));
  savedCredentials.channel = (channel >= 1 && channel <= 13) ? channel : 0;
  selectedSSID = ssid;
  selectedChannel = savedCredentials.channel;
  haveCredentials = true;
  return true;
}

void eraseCredentials() {
  if (preferencesReady) {
    preferences.remove("ssid");
    preferences.remove("password");
    preferences.remove("channel");
  }

  memset(&savedCredentials, 0, sizeof(savedCredentials));
  haveCredentials = false;
  selectedSSID = "";
  selectedChannel = 0;
}

// -----------------------------------------------------------------------------
// TX POWER / NAT
// -----------------------------------------------------------------------------

void applyRadioSettings() {
  // Avoid modem-sleep latency and keep AP service responsive during STA traffic.
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);

  // Keep the AP at 20 MHz (HT20): usually more robust in crowded 2.4 GHz
  // environments than HT40. Keep legacy b/g/n rates enabled for compatibility.
  esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);
  esp_wifi_set_protocol(WIFI_IF_AP,
                        WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);

  // ESP32-WROOM-32 datasheet lists 19.5 dBm typical for 802.11b and lower
  // typical output for 11g/11n rates. Do not request an unsupported RF boost.
  WiFi.setTxPower(REQUESTED_TX_POWER);
}

void applyMaximumTransmitPower() {
  // Kept as a wrapper so existing call sites remain explicit.
  applyRadioSettings();
}

bool alignAPChannel(uint8_t channel) {
  if (channel < 1 || channel > 13) return false;
  if (channel == currentAPChannel) return true;

  addLog("Aligning repeater radio to upstream channel " + String(channel));
  // AP and STA share one 2.4 GHz radio. The AP must follow the upstream
  // channel; connected AP clients may briefly reassociate during this switch.
  const esp_err_t result = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
  if (result == ESP_OK) {
    currentAPChannel = channel;
    applyRadioSettings();
    addLog("Repeater AP channel changed to " + String(channel));
    return true;
  }
  addLog("Channel alignment failed; station may migrate AP channel on join");
  return false;
}

void setNAT(bool enable) {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 4)
  if (enable && WiFi.status() != WL_CONNECTED) {
    natActive = false;
    return;
  }

  const bool ok = WiFi.AP.enableNAPT(enable);
  natActive = ok && enable;
  if (enable) addLog(ok ? "NAT enabled" : "NAT enable failed");
  else if (ok) addLog("NAT disabled");
  else addLog("NAT disable request did not complete");
#else
  (void)enable;
  natActive = false;
  addLog("NAT unavailable in this Arduino-ESP32 core");
#endif
}

// -----------------------------------------------------------------------------
// WIFI CONNECTION CONTROL
// -----------------------------------------------------------------------------

bool isDefinitePasswordFailure(uint8_t reason) {
  return reason == WIFI_REASON_AUTH_FAIL ||
         reason == WIFI_REASON_802_1X_AUTH_FAILED;
}

bool isHandshakeTimeout(uint8_t reason) {
  return reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
         reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
}

void startCandidateJoin(bool retrying) {
  // Disconnect the station only; the repeater AP remains enabled.
  WiFi.disconnect(false);
  delay(80);

  if (candidateChannel >= 1 && candidateChannel <= 13) {
    alignAPChannel(candidateChannel);
  }

  applyRadioSettings();
  WiFi.begin(candidateSSID.c_str(), candidatePassword.c_str());
  candidateJoinStarted = millis();
  candidateRetryAt = 0;
  connectionDialogState = retrying ? CONNECT_DIALOG_RECONNECTING
                                   : CONNECT_DIALOG_CONNECTING;
  addLog(String(retrying ? "Retrying upstream Wi-Fi: " : "Connecting to upstream Wi-Fi: ") + candidateSSID);
}

void beginCandidateConnection(const String &ssid, const String &password,
                              uint8_t channel) {
  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) {
    addLog("Rejected invalid Wi-Fi credentials");
    connectionDialogState = CONNECT_DIALOG_IDLE;
    return;
  }

  candidateSSID = ssid;
  candidatePassword = password;
  candidateChannel = (channel >= 1 && channel <= 13) ? channel : 0;
  candidateLastDisconnectReason = 0;
  candidateHandshakeTimeouts = 0;
  candidateRetryCount = 0;
  candidateRetryDelayMs = 4000UL;
  candidateRetryAt = 0;
  candidateConnectionActive = true;

  selectedSSID = ssid;
  selectedChannel = candidateChannel;
  portalMode = true;
  retryDelayMs = CONNECT_TIMEOUT_BEFORE_RETRY_MS;
  reconnectAttempts = 0;
  lastReconnectAttempt = millis();

  startCandidateJoin(false);
}

void scheduleCandidateRetry(uint8_t reason, const String &description) {
  if (!candidateConnectionActive) return;
  candidateLastDisconnectReason = reason;
  connectionDialogState = CONNECT_DIALOG_RECONNECTING;
  candidateRetryAt = millis() + candidateRetryDelayMs;
  candidateRetryCount++;
  reconnectAttempts++;
  addLog(description + "; retry scheduled");

  if (candidateRetryDelayMs < MAX_RETRY_DELAY_MS) {
    candidateRetryDelayMs *= 2UL;
    if (candidateRetryDelayMs > MAX_RETRY_DELAY_MS) {
      candidateRetryDelayMs = MAX_RETRY_DELAY_MS;
    }
  }
}

void maintainCandidateConnection() {
  if (!candidateConnectionActive || WiFi.status() == WL_CONNECTED ||
      connectionDialogState == CONNECT_DIALOG_WRONG_PASSWORD) {
    return;
  }

  const uint32_t now = millis();
  if ((connectionDialogState == CONNECT_DIALOG_CONNECTING ||
       connectionDialogState == CONNECT_DIALOG_RECONNECTING) &&
      candidateRetryAt == 0 &&
      (uint32_t)(now - candidateJoinStarted) >= CONNECT_TIMEOUT_BEFORE_RETRY_MS) {
    scheduleCandidateRetry(candidateLastDisconnectReason,
                            "Upstream connection timed out; checking signal and retrying");
  }

  if (connectionDialogState == CONNECT_DIALOG_RECONNECTING && candidateRetryAt != 0 &&
      (int32_t)(now - candidateRetryAt) >= 0) {
    startCandidateJoin(true);
  }
}

void reconnectSavedNetwork(bool manualRequest) {
  if (!haveCredentials) {
    addLog("No saved upstream Wi-Fi; choose a network first");
    return;
  }

  if (manualRequest) addLog("Manual reconnect requested");

  lastReconnectAttempt = millis();
  retryDelayMs = CONNECT_TIMEOUT_BEFORE_RETRY_MS;
  reconnectAttempts++;

  WiFi.disconnect(false);
  delay(80);
  if (savedCredentials.channel >= 1 && savedCredentials.channel <= 13) {
    alignAPChannel(savedCredentials.channel);
  }
  applyRadioSettings();
  WiFi.begin(savedCredentials.ssid, savedCredentials.password);
}

void processWiFiEvents() {
  uint32_t events = 0;
  uint8_t reason = 0;
  portENTER_CRITICAL(&wifiEventMux);
  events = pendingWiFiEvents;
  pendingWiFiEvents = 0;
  reason = pendingDisconnectReason;
  pendingDisconnectReason = 0;
  portEXIT_CRITICAL(&wifiEventMux);

  if (events & EVT_STA_CONNECTED) {
    addLog("Upstream access point association established");
  }
  if (events & EVT_STA_GOT_IP) {
    addLog("Upstream DHCP address received");
  }
  if (events & EVT_STA_DISCONNECTED) {
    addLog("Wi-Fi disconnect event; reason code " + String(reason));

    if (candidateConnectionActive &&
        connectionDialogState != CONNECT_DIALOG_CONNECTED &&
        connectionDialogState != CONNECT_DIALOG_WRONG_PASSWORD) {
      if (isDefinitePasswordFailure(reason)) {
        candidateLastDisconnectReason = reason;
        candidateRetryAt = 0;
        connectionDialogState = CONNECT_DIALOG_WRONG_PASSWORD;
        addLog("Upstream authentication rejected; waiting for a corrected password");
      } else if (isHandshakeTimeout(reason)) {
        candidateHandshakeTimeouts++;
        if (candidateHandshakeTimeouts >= 3) {
          candidateLastDisconnectReason = reason;
          candidateRetryAt = 0;
          connectionDialogState = CONNECT_DIALOG_WRONG_PASSWORD;
          addLog("Repeated Wi-Fi handshake failures; password or signal may be the cause");
        } else {
          scheduleCandidateRetry(reason,
              "Wi-Fi handshake timed out; signal may be weak or password may be incorrect");
        }
      } else if (reason != WIFI_REASON_ASSOC_LEAVE && reason != WIFI_REASON_AUTH_LEAVE) {
        scheduleCandidateRetry(reason,
            "Upstream Wi-Fi unavailable (weak signal or access point not found)");
      }
      // ASSOC_LEAVE/AUTH_LEAVE are expected when this sketch deliberately
      // disconnects the STA before joining or retrying another connection.
    }
  }
  if (events & EVT_AP_CLIENT_CONNECTED) addLog("A device associated with repeater AP");
  if (events & EVT_AP_CLIENT_DISCONNECTED) addLog("A device left repeater AP");
}

void maintainUpstreamConnection() {
  const bool connected = WiFi.status() == WL_CONNECTED;

  if (connected && candidateConnectionActive &&
      connectionDialogState != CONNECT_DIALOG_WRONG_PASSWORD) {
    uint8_t actualChannel = (WiFi.channel() >= 1 && WiFi.channel() <= 13)
                               ? (uint8_t)WiFi.channel() : candidateChannel;
    if (!saveCredentials(candidateSSID, candidatePassword, actualChannel)) {
      // Keep the working credentials in RAM even if NVS is unavailable.
      memset(&savedCredentials, 0, sizeof(savedCredentials));
      candidateSSID.toCharArray(savedCredentials.ssid, sizeof(savedCredentials.ssid));
      candidatePassword.toCharArray(savedCredentials.password, sizeof(savedCredentials.password));
      savedCredentials.channel = actualChannel;
      selectedSSID = candidateSSID;
      selectedChannel = actualChannel;
      haveCredentials = true;
      addLog("NVS save unavailable; working credentials retained for this session");
    } else {
      addLog("Verified upstream credentials saved to flash");
    }
    connectionDialogState = CONNECT_DIALOG_CONNECTED;
    candidateConnectionActive = false;
    candidateRetryAt = 0;
    candidatePassword = "";
  }

  if (connected && !upstreamWasConnected) {
    upstreamWasConnected = true;
    hasEverConnected = true;
    portalMode = false;
    retryDelayMs = CONNECT_TIMEOUT_BEFORE_RETRY_MS;
    reconnectAttempts = 0;
    lastConnectedSSID = WiFi.SSID();

    addLog("Upstream Wi-Fi connected: " + lastConnectedSSID);
    addLog("Upstream IP: " + WiFi.localIP().toString());
    const int connectedChannel = WiFi.channel();
    if (connectedChannel >= 1 && connectedChannel <= 13) {
      currentAPChannel = (uint8_t)connectedChannel;
      selectedChannel = currentAPChannel;
      savedCredentials.channel = currentAPChannel;
      if (preferencesReady) preferences.putUChar("channel", currentAPChannel);
      addLog("Repeater operating channel: " + String(currentAPChannel));
    }
    applyRadioSettings();
    setNAT(true);
  }

  if (!connected && upstreamWasConnected) {
    upstreamWasConnected = false;
    portalMode = true;
    addLog("Upstream Wi-Fi disconnected");
    if (natActive) setNAT(false);
  }

  if (!connected && haveCredentials && !candidateConnectionActive && !scanInProgress) {
    const uint32_t now = millis();
    if ((uint32_t)(now - lastReconnectAttempt) >= retryDelayMs) {
      lastReconnectAttempt = now;
      reconnectAttempts++;
      addLog("Reconnecting to " + String(savedCredentials.ssid));
      WiFi.begin(savedCredentials.ssid, savedCredentials.password);
      applyRadioSettings();

      if (retryDelayMs < MAX_RETRY_DELAY_MS) {
        retryDelayMs *= 2UL;
        if (retryDelayMs > MAX_RETRY_DELAY_MS) retryDelayMs = MAX_RETRY_DELAY_MS;
      }
    }
  }
}

// -----------------------------------------------------------------------------
// ASYNCHRONOUS WIFI SCAN
// -----------------------------------------------------------------------------

void handleScanStart() {
  if (scanInProgress) {
    server.send(200, "application/json", "{\"ok\":true,\"scanning\":true}");
    return;
  }

  const int16_t oldState = WiFi.scanComplete();
  if (oldState >= 0) WiFi.scanDelete();

  addLog("Wi-Fi scan started");
  const int16_t result = WiFi.scanNetworks(true, true, false, 120, 0);

  if (result == -1) {
    scanInProgress = true;
    server.send(200, "application/json", "{\"ok\":true,\"scanning\":true}");
  } else if (result >= 0) {
    scanInProgress = false;
    addLog("Wi-Fi scan completed: " + String(result) + " networks");
    server.send(200, "application/json", "{\"ok\":true,\"scanning\":false}");
  } else {
    scanInProgress = false;
    addLog("Wi-Fi scan could not start");
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"Scan could not start\"}");
  }
}

void handleScanResults() {
  const int16_t count = WiFi.scanComplete();

  if (count == -1) {
    scanInProgress = true;
    server.send(200, "application/json", "{\"scanning\":true,\"networks\":[]}");
    return;
  }

  if (count == -2) {
    scanInProgress = false;
    server.send(200, "application/json", "{\"scanning\":false,\"networks\":[]}");
    return;
  }

  String json;
  json.reserve(1200);
  json = "{\"scanning\":false,\"networks\":[";

  String seen[64];
  uint8_t seenCount = 0;
  bool first = true;

  for (int16_t i = 0; i < count; i++) {
    String ssid = WiFi.SSID((uint8_t)i);
    if (ssid.length() == 0) continue;

    bool duplicate = false;
    for (uint8_t j = 0; j < seenCount; j++) {
      if (seen[j] == ssid) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) continue;
    if (seenCount < 64) seen[seenCount++] = ssid;

    const int32_t rssi = WiFi.RSSI((uint8_t)i);
    const bool secure = WiFi.encryptionType((uint8_t)i) != WIFI_AUTH_OPEN;

    if (!first) json += ",";
    first = false;

    json += "{\"ssid\":\"" + jsonEscape(ssid) + "\"";
    json += ",\"rssi\":" + String(rssi);
    json += ",\"channel\":" + String(WiFi.channel((uint8_t)i));
    json += ",\"secure\":" + String(secure ? "true" : "false");
    json += "}";
  }

  json += "]}";
  scanInProgress = false;
  WiFi.scanDelete();
  addLog("Wi-Fi scan results delivered");
  server.send(200, "application/json", json);
}

// -----------------------------------------------------------------------------
// CORE 4.x DHCP DNS SETUP
// -----------------------------------------------------------------------------

void configureAPDHCPDNS() {
  esp_netif_t *apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (apNetif == NULL) {
    addLog("AP network interface handle unavailable; DHCP DNS uses default");
    return;
  }

  esp_err_t stopResult = esp_netif_dhcps_stop(apNetif);
  if (stopResult != ESP_OK && stopResult != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
    addLog("Could not pause AP DHCP while setting DNS");
    return;
  }

  // ESP-IDF 6 no longer implicitly advertises a custom DNS server when the
  // DHCP DNS option is enabled. Explicitly set the AP address as the DNS server
  // and enable the DHCP option so clients send queries to this ESP32's proxy.
  esp_netif_dns_info_t dnsInfo = {};
  dnsInfo.ip.type = ESP_IPADDR_TYPE_V4;
  dnsInfo.ip.u_addr.ip4.addr = static_cast<uint32_t>(AP_IP);
  const esp_err_t dnsResult = esp_netif_set_dns_info(
    apNetif, ESP_NETIF_DNS_MAIN, &dnsInfo);

  dhcps_offer_t dnsOffer = OFFER_DNS;
  const esp_err_t optionResult = esp_netif_dhcps_option(
    apNetif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
    &dnsOffer, sizeof(dnsOffer));

  const esp_err_t startResult = esp_netif_dhcps_start(apNetif);
  const bool dhcpStarted = (startResult == ESP_OK ||
                            startResult == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED);
  if (dnsResult == ESP_OK && optionResult == ESP_OK && dhcpStarted) {
    addLog("AP DHCP advertises local DNS proxy address");
  } else {
    addLog("AP DHCP DNS setup incomplete; local portal may need manual IP");
  }
}

// -----------------------------------------------------------------------------
// DNS PROXY + CAPTIVE PORTAL
// -----------------------------------------------------------------------------

bool parseDNSQuestion(const uint8_t *packet, uint16_t length,
                      String &domain, uint16_t &qtype, uint16_t &questionEnd) {
  if (length < 17) return false;
  const uint16_t qdCount = ((uint16_t)packet[4] << 8) | packet[5];
  if (qdCount != 1) return false;

  uint16_t pos = 12;
  domain = "";
  uint16_t totalNameLength = 0;

  while (pos < length) {
    const uint8_t labelLength = packet[pos++];
    if (labelLength == 0) break;
    if ((labelLength & 0xC0) != 0 || labelLength > 63) return false;
    if ((uint32_t)pos + labelLength > length) return false;

    if (domain.length() > 0) domain += ".";
    for (uint8_t i = 0; i < labelLength; i++) {
      char c = (char)packet[pos++];
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      domain += c;
      totalNameLength++;
      if (totalNameLength > 120) return false;
    }
  }

  if (pos + 4 > length) return false;
  qtype = ((uint16_t)packet[pos] << 8) | packet[pos + 1];
  questionEnd = pos + 4;
  return true;
}

bool isLocalDashboardDomain(const String &domain) {
  return domain == LOCAL_DOMAIN_1 || domain == LOCAL_DOMAIN_2 ||
         domain == "esprepeater.local";
}


void sendDNSResponse(IPAddress clientIP, uint16_t clientPort,
                     const uint8_t *query, uint16_t queryLength,
                     uint16_t questionEnd, uint16_t qtype,
                     bool includeAPAddress, bool serverFailure) {
  uint8_t response[512];
  if (queryLength < 12 || questionEnd < 17 || questionEnd > queryLength) return;
  if (includeAPAddress && qtype == 1 && questionEnd + 16 > sizeof(response)) return;

  // Return just the header + question. This avoids copying large EDNS request
  // sections into a fixed-size response buffer.
  memcpy(response, query, questionEnd);
  response[2] = (uint8_t)(query[2] | 0x80);  // QR=1
  response[3] = (uint8_t)((query[3] & 0x10) | 0x80); // preserve CD; RA=1
  response[4] = 0; response[5] = 1; // QDCOUNT=1
  response[6] = 0;
  response[7] = (includeAPAddress && qtype == 1 && !serverFailure) ? 1 : 0;
  response[8] = 0; response[9] = 0;
  response[10] = 0; response[11] = 0;

  uint16_t outLength = questionEnd;
  if (includeAPAddress && qtype == 1 && !serverFailure) {
    response[outLength++] = 0xC0; response[outLength++] = 0x0C;
    response[outLength++] = 0x00; response[outLength++] = 0x01; // A
    response[outLength++] = 0x00; response[outLength++] = 0x01; // IN
    response[outLength++] = 0x00; response[outLength++] = 0x00;
    response[outLength++] = 0x00; response[outLength++] = 0x3C; // TTL 60s
    response[outLength++] = 0x00; response[outLength++] = 0x04;
    response[outLength++] = AP_IP[0];
    response[outLength++] = AP_IP[1];
    response[outLength++] = AP_IP[2];
    response[outLength++] = AP_IP[3];
  } else if (serverFailure) {
    response[3] = (uint8_t)((response[3] & 0xF0) | 0x02); // SERVFAIL
  }

  if (dnsListener.beginPacket(clientIP, clientPort)) {
    dnsListener.write(response, outLength);
    dnsListener.endPacket();
  }
}

void startDNSProxy() {
  const bool listenOK = dnsListener.begin(53);
  const bool forwardOK = dnsForwarder.begin(53000);
  dnsProxyStarted = listenOK && forwardOK;
  addLog(dnsProxyStarted ? "DNS portal/proxy started" : "DNS service failed to start");
}

int findFreeDnsSlot() {
  for (uint8_t i = 0; i < DNS_PENDING_MAX; i++) {
    if (!pendingDns[i].used) return i;
  }
  return -1;
}

int findDnsSlotByForwardedId(uint16_t id, const IPAddress &resolver) {
  for (uint8_t i = 0; i < DNS_PENDING_MAX; i++) {
    if (pendingDns[i].used && pendingDns[i].forwardedId == id &&
        pendingDns[i].resolver == resolver) return i;
  }
  return -1;
}

uint16_t allocateForwardDnsId() {
  // Keep generated transaction IDs distinct from all requests currently pending.
  for (uint16_t tries = 0; tries < 0xFFFF; tries++) {
    nextForwardDnsId++;
    bool inUse = false;
    for (uint8_t i = 0; i < DNS_PENDING_MAX; i++) {
      if (pendingDns[i].used && pendingDns[i].forwardedId == nextForwardDnsId) {
        inUse = true;
        break;
      }
    }
    if (!inUse) return nextForwardDnsId;
  }
  return (uint16_t)esp_random();
}

void processDNSProxy() {
  if (!dnsProxyStarted) return;

  // Expire old lookups so one lost upstream DNS response cannot block clients.
  const uint32_t now = millis();
  for (uint8_t i = 0; i < DNS_PENDING_MAX; i++) {
    if (pendingDns[i].used && (uint32_t)(now - pendingDns[i].sentAt) > 3000UL) {
      pendingDns[i].used = false;
    }
  }

  // Process any upstream DNS replies. Each forwarded request has its own ID,
  // so several phone/browser lookups can be outstanding simultaneously.
  for (uint8_t n = 0; n < DNS_PENDING_MAX; n++) {
    const int packetSize = dnsForwarder.parsePacket();
    if (packetSize <= 0) break;

    uint8_t reply[512];
    const IPAddress sourceIP = dnsForwarder.remoteIP();
    const uint16_t sourcePort = dnsForwarder.remotePort();
    const int bytesRead = dnsForwarder.read(reply, sizeof(reply));
    if (bytesRead < 12 || sourcePort != 53) continue;

    const uint16_t id = ((uint16_t)reply[0] << 8) | reply[1];
    const int slot = findDnsSlotByForwardedId(id, sourceIP);
    if (slot < 0) continue;

    reply[0] = (uint8_t)(pendingDns[slot].originalId >> 8);
    reply[1] = (uint8_t)(pendingDns[slot].originalId & 0xFF);
    if (dnsListener.beginPacket(pendingDns[slot].clientIP, pendingDns[slot].clientPort)) {
      dnsListener.write(reply, (size_t)bytesRead);
      dnsListener.endPacket();
    }
    pendingDns[slot].used = false;
  }

  // Handle a small batch of client requests per loop so HTTP polling stays fast.
  for (uint8_t n = 0; n < 4; n++) {
    const int packetSize = dnsListener.parsePacket();
    if (packetSize <= 0) break;

    const IPAddress clientIP = dnsListener.remoteIP();
    const uint16_t clientPort = dnsListener.remotePort();
    uint8_t query[512];
    const int bytesRead = dnsListener.read(query, sizeof(query));
    if (bytesRead < 17 || clientPort == 53) continue;

    String domain;
    uint16_t qtype = 0;
    uint16_t questionEnd = 0;
    if (!parseDNSQuestion(query, (uint16_t)bytesRead, domain, qtype, questionEnd)) continue;

    const bool localAlias = isLocalDashboardDomain(domain);
    if (localAlias || portalMode || WiFi.status() != WL_CONNECTED) {
      sendDNSResponse(clientIP, clientPort, query, (uint16_t)bytesRead,
                      questionEnd, qtype, true, false);
      continue;
    }

    IPAddress resolver = WiFi.dnsIP(0);
    if (resolver == IPAddress(0, 0, 0, 0)) resolver = IPAddress(1, 1, 1, 1);

    const int slot = findFreeDnsSlot();
    if (slot < 0) {
      sendDNSResponse(clientIP, clientPort, query, (uint16_t)bytesRead,
                      questionEnd, qtype, false, true);
      continue;
    }

    const uint16_t originalId = ((uint16_t)query[0] << 8) | query[1];
    const uint16_t forwardedId = allocateForwardDnsId();
    query[0] = (uint8_t)(forwardedId >> 8);
    query[1] = (uint8_t)(forwardedId & 0xFF);

    bool sent = false;
    if (dnsForwarder.beginPacket(resolver, 53)) {
      dnsForwarder.write(query, (size_t)bytesRead);
      sent = dnsForwarder.endPacket();
    }

    if (sent) {
      pendingDns[slot].used = true;
      pendingDns[slot].clientIP = clientIP;
      pendingDns[slot].clientPort = clientPort;
      pendingDns[slot].originalId = originalId;
      pendingDns[slot].forwardedId = forwardedId;
      pendingDns[slot].resolver = resolver;
      pendingDns[slot].sentAt = now;
    } else {
      // Restore the client's transaction ID before returning SERVFAIL.
      query[0] = (uint8_t)(originalId >> 8);
      query[1] = (uint8_t)(originalId & 0xFF);
      sendDNSResponse(clientIP, clientPort, query, (uint16_t)bytesRead,
                      questionEnd, qtype, false, true);
    }
  }
}

// -----------------------------------------------------------------------------
// DASHBOARD HTML
// -----------------------------------------------------------------------------

const char DASHBOARD_HTML[] PROGMEM = R"ESPHTML(
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0b1220">
<title>ESP Repeater</title>
<style>
:root{color-scheme:dark;--bg:#0b1220;--panel:#121e30;--panel2:#17263b;--line:#263952;--muted:#91a4bd;--text:#edf4ff;--blue:#4d9cff;--green:#35d39a;--red:#ff7185;--amber:#ffc66d}
*{box-sizing:border-box}body{margin:0;background:radial-gradient(ellipse at 20% 0%,#162b49 0,#0b1220 48%);font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial,sans-serif;color:var(--text);min-height:100vh}
header{padding:22px max(18px,calc((100vw - 1080px)/2));background:rgba(12,22,38,.82);border-bottom:1px solid var(--line);display:flex;align-items:center;justify-content:space-between;gap:14px;position:sticky;top:0;z-index:3;backdrop-filter:blur(12px)}
.brand{display:flex;align-items:center;gap:12px}.logo{width:42px;height:42px;border-radius:13px;background:linear-gradient(145deg,#237bdf,#3ac6b3);display:grid;place-items:center;font-weight:900;font-size:21px;color:white}.brand h1{font-size:18px;margin:0}.brand p{font-size:12px;color:var(--muted);margin:3px 0 0}.pill{border:1px solid var(--line);border-radius:100px;padding:7px 11px;font-size:12px;color:var(--muted);white-space:nowrap}.dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--amber);margin-right:6px}.dot.good{background:var(--green)}.dot.bad{background:var(--red)}
main{max-width:1080px;margin:auto;padding:22px 18px 44px}.hero{border:1px solid #294363;background:linear-gradient(120deg,rgba(22,49,80,.95),rgba(18,32,52,.94));border-radius:20px;padding:22px;display:flex;align-items:center;justify-content:space-between;gap:18px;flex-wrap:wrap;margin-bottom:17px}.hero h2{font-size:23px;margin:0 0 7px}.hero p{color:#b3c3d8;margin:0;font-size:13px;line-height:1.5}.actions{display:flex;gap:9px;flex-wrap:wrap}
button{font:inherit;cursor:pointer;border:0;border-radius:10px;padding:11px 15px;background:#2c87ee;color:#fff;font-weight:650;transition:.15s}button:hover{filter:brightness(1.1)}button:disabled{opacity:.5;cursor:wait}.secondary{background:#273850;color:#dce9fa}.danger{background:#542b3a;color:#ffc6d0}.grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:13px}.card,.panel{background:rgba(18,30,48,.94);border:1px solid var(--line);border-radius:15px;padding:17px;min-width:0}.card .label{color:var(--muted);font-size:11px;letter-spacing:.09em;font-weight:750}.card .value{font-size:20px;font-weight:750;margin-top:10px;overflow-wrap:anywhere}.card .sub{font-size:12px;color:var(--muted);margin-top:6px;overflow-wrap:anywhere}.good{color:var(--green)}.bad{color:var(--red)}.blue{color:#79b7ff}.amber{color:var(--amber)}.panel{margin-top:14px}.panelHead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.panel h3{font-size:14px;margin:0}.logbox{height:245px;overflow:auto;background:#080f1b;border:1px solid #1d2d43;border-radius:10px;padding:12px;font:12px/1.8 ui-monospace,SFMono-Regular,Consolas,monospace;color:#a8d9e8}.logline{border-bottom:1px solid rgba(80,110,145,.13);padding:2px 0;overflow-wrap:anywhere}.hint{font-size:12px;color:var(--muted);line-height:1.5;margin-top:12px}.modal{position:fixed;inset:0;background:rgba(0,0,0,.68);display:none;align-items:center;justify-content:center;padding:16px;z-index:10}.modal.show{display:flex}.sheet{width:min(100%,480px);max-height:min(82vh,720px);overflow:auto;border:1px solid #344b68;background:#101c2e;border-radius:18px;padding:18px;box-shadow:0 22px 80px #0009}.sheetHead{display:flex;align-items:center;justify-content:space-between;gap:12px}.sheet h3{margin:0;font-size:18px}.close{background:#26374f;padding:7px 11px}.networkList{display:flex;flex-direction:column;gap:8px;margin-top:16px}.network{display:flex;width:100%;justify-content:space-between;align-items:center;text-align:left;gap:12px;background:#1a2a40;border:1px solid #2a405d;padding:13px}.netname{font-weight:700;overflow-wrap:anywhere}.netmeta{font-size:11px;color:var(--muted);margin-top:4px}.netright{font-size:12px;color:#b6c9df;white-space:nowrap}.field{width:100%;background:#081321;border:1px solid #334963;border-radius:10px;padding:13px;color:#fff;font:inherit;margin:8px 0 13px;outline:none}.field:focus{border-color:var(--blue)}.full{width:100%}.notice{font-size:12px;color:var(--muted);margin:10px 0;line-height:1.5}.empty{color:var(--muted);font-size:13px;padding:18px;text-align:center}.spinner{display:inline-block;width:13px;height:13px;border:2px solid #7289a5;border-top-color:transparent;border-radius:50%;animation:spin .7s linear infinite;vertical-align:-2px;margin-right:7px}@keyframes spin{to{transform:rotate(360deg)}}footer{text-align:center;color:#71849e;font-size:11px;padding:22px 10px 0}
@media(max-width:760px){.grid{grid-template-columns:repeat(2,minmax(0,1fr))}.hero{align-items:flex-start}.hero h2{font-size:20px}}
@media(max-width:430px){.grid{grid-template-columns:1fr 1fr;gap:9px}.card{padding:13px}.card .value{font-size:17px}.hero{padding:17px}.actions{width:100%}.actions button{flex:1}.pill{font-size:10px}}
</style>
</head>
<body>
<header>
  <div class="brand"><div class="logo">E</div><div><h1>ESP Repeater</h1><p>Wireless network control center</p></div></div>
  <div class="pill"><span id="stateDot" class="dot"></span><span id="headerState">Starting</span></div>
</header>
<main>
  <section class="hero">
    <div><h2>Network overview</h2><p id="heroText">Manage the upstream Wi-Fi connection and repeater access point.</p></div>
    <div class="actions"><button id="chooseWifi" onclick="openWifi()">＋ Connect to Wi-Fi</button><button class="secondary" onclick="manualReconnect()">Reconnect</button></div>
  </section>

  <section class="grid">
    <div class="card"><div class="label">UPSTREAM WI-FI</div><div id="upState" class="value amber">Checking…</div><div id="upSSID" class="sub">No network selected</div></div>
    <div class="card"><div class="label">REPEATER ACCESS POINT</div><div id="apState" class="value good">ACTIVE</div><div id="apSSID" class="sub">ESP32-Repeater</div></div>
    <div class="card"><div class="label">INTERNET SHARING / NAT</div><div id="natState" class="value amber">Checking…</div><div id="natInfo" class="sub">Depends on installed ESP32 core</div></div>
    <div class="card"><div class="label">UPSTREAM SIGNAL</div><div id="rssi" class="value blue">—</div><div class="sub">Signal received by ESP32</div></div>
    <div class="card"><div class="label">CONNECTED DEVICES</div><div id="clients" class="value blue">0</div><div class="sub">Devices connected to repeater</div></div>
    <div class="card"><div class="label">ROUTER UPTIME</div><div id="uptime" class="value">—</div><div class="sub">Since last restart</div></div>
    <div class="card"><div class="label">UPSTREAM IP</div><div id="staIP" class="value">—</div><div class="sub" id="gateway">Gateway: —</div></div>
    <div class="card"><div class="label">DASHBOARD / AP IP</div><div id="apIP" class="value">192.168.77.1</div><div class="sub">http://esprepeater.com</div></div>
    <div class="card"><div class="label">FREE MEMORY</div><div id="heap" class="value">—</div><div class="sub">Available heap RAM</div></div>
    <div class="card"><div class="label">TRANSMIT POWER</div><div id="tx" class="value">19.5 dBm</div><div class="sub">Maximum API setting requested</div></div>
    <div class="card"><div class="label">RECEIVE GAIN</div><div class="value">Automatic</div><div class="sub">Controlled by ESP32 radio hardware</div></div>
    <div class="card"><div class="label">RECONNECT ATTEMPTS</div><div id="attempts" class="value">0</div><div class="sub">Automatic retry counter</div></div>
    <div class="card"><div class="label">REPEATER CHANNEL</div><div id="apChannel" class="value blue">—</div><div class="sub">Follows upstream hotspot channel</div></div>
  </section>

  <section class="panel">
    <div class="panelHead"><h3>System event log</h3><button class="secondary" onclick="clearLogs()">Clear logs</button></div>
    <div id="logs" class="logbox"><div class="empty">Waiting for events…</div></div>
    <div class="hint">Connection attempts, disconnects, reconnections, scan activity and connected-device count changes appear here. Logs are kept in RAM and reset when the ESP32 restarts.</div>
  </section>
  <footer>ESP Repeater · Local management interface · No cloud account required</footer>
</main>

<div class="modal" id="wifiModal" role="dialog" aria-modal="true" aria-label="Choose Wi-Fi network">
  <div class="sheet">
    <div class="sheetHead"><h3>Choose upstream Wi-Fi</h3><button class="close" onclick="closeWifi()">✕</button></div>
    <p class="notice">The ESP32 keeps its repeater network running. Because it has one Wi-Fi radio, its AP must use the upstream hotspot's channel. Your phone may briefly disconnect during the channel change; reconnect to <b>ESP32-Repeater</b> if it does.</p>
    <button id="scanButton" class="secondary full" onclick="scanNetworks()">↻ Scan for networks</button>
    <div id="scanMessage" class="notice">Tap scan to find nearby 2.4 GHz networks.</div>
    <div id="networkList" class="networkList"></div>
  </div>
</div>

<div class="modal" id="passwordModal" role="dialog" aria-modal="true" aria-label="Wi-Fi password">
  <div class="sheet">
    <div class="sheetHead"><h3>Connect to network</h3></div>
    <p class="notice">Selected network: <b id="selectedNetwork">—</b></p>
    <label id="passwordLabel" for="wifiPassword">Wi-Fi password</label>
    <input id="wifiPassword" class="field" type="password" maxlength="63" autocomplete="off" placeholder="Enter Wi-Fi password">
    <div class="notice" id="passwordNotice">For a normal WPA/WPA2 network, enter its password.</div>
    <button id="connectButton" class="full" onclick="submitConnection()">Connect</button>
    <p id="connectError" class="notice" aria-live="polite">The dialog will close only after the ESP32 is connected and has received an IP address.</p>
  </div>
</div>

<script>
const $ = id => document.getElementById(id);
let chosenSSID = '';
let chosenSecure = true;
let chosenChannel = 0;
let scanTimer = null;
let lastLogJSON = '';

function showModal(id){ $(id).classList.add('show'); }
function hideModal(id){ $(id).classList.remove('show'); }
function openWifi(){ showModal('wifiModal'); scanNetworks(); }
function closeWifi(){ hideModal('wifiModal'); }
let connectionPollTimer = null;
let connectionPollBusy = false;
let connectionUiState = 'idle';

function closePassword(){
  // The password dialog is intentionally locked open until the ESP32 confirms
  // a working STA connection and an IP address.
  if(connectionUiState === 'connected') hideModal('passwordModal');
}

function stopConnectionPolling(){
  if(connectionPollTimer){ clearInterval(connectionPollTimer); connectionPollTimer = null; }
}

function startConnectionPolling(){
  stopConnectionPolling();
  pollConnectionStatus();
  connectionPollTimer = setInterval(pollConnectionStatus, 1100);
}

async function pollConnectionStatus(){
  if(connectionPollBusy) return;
  connectionPollBusy = true;
  try{
    const r = await fetch('/api/connect/status', {cache:'no-store'});
    const data = await r.json();
    connectionUiState = data.state || 'connecting';
    if(connectionUiState === 'connected'){
      stopConnectionPolling();
      $('connectButton').disabled = true;
      $('connectButton').textContent = 'Connected';
      $('connectError').textContent = 'Connected successfully. Credentials have been saved. Closing…';
      setTimeout(() => closePassword(), 650);
      refreshAll();
      return;
    }
    if(connectionUiState === 'wrong_password'){
      $('connectButton').disabled = false;
      $('connectButton').textContent = 'Try again';
      $('connectError').textContent = data.message || 'Authentication failed. Check the password and try again.';
      return;
    }
    if(connectionUiState === 'reconnecting'){
      $('connectButton').disabled = false;
      $('connectButton').textContent = 'Retry now / change password';
      $('connectError').textContent = (data.message || 'Weak or unavailable Wi-Fi signal. Reconnecting…') + ' You can edit the password and retry.';
      return;
    }
    $('connectButton').disabled = true;
    $('connectButton').textContent = 'Connecting…';
    $('connectError').textContent = data.message || 'Connecting to the selected Wi-Fi network…';
  }catch(e){
    // AP channel alignment may briefly disconnect the browser from the ESP32.
    // Keep the modal and polling alive; the page will recover when Wi-Fi returns.
    $('connectError').textContent = 'Reconnecting to the ESP32 dashboard… the connection check will resume automatically.';
  }finally{
    connectionPollBusy = false;
  }
}

function setScanning(active, message){
  $('scanButton').disabled = active;
  $('scanButton').innerHTML = active ? '<span class="spinner"></span>Scanning…' : '↻ Scan again';
  $('scanMessage').textContent = message;
}

async function scanNetworks(){
  if(scanTimer){ clearTimeout(scanTimer); scanTimer = null; }
  $('networkList').replaceChildren();
  setScanning(true, 'Scanning nearby 2.4 GHz networks…');
  try{
    const r = await fetch('/api/scan', {method:'POST', cache:'no-store'});
    if(!r.ok) throw new Error('Could not start scan');
    pollScanResults();
  }catch(e){ setScanning(false, e.message); }
}

async function pollScanResults(){
  try{
    const r = await fetch('/api/scan/results', {cache:'no-store'});
    const data = await r.json();
    if(data.scanning){
      setScanning(true, 'Searching… this can take several seconds.');
      scanTimer = setTimeout(pollScanResults, 900);
      return;
    }
    setScanning(false, (data.networks || []).length + ' network(s) found. Select one to continue.');
    renderNetworks(data.networks || []);
  }catch(e){
    setScanning(false, 'Scan result unavailable. Tap Scan again.');
  }
}

function renderNetworks(networks){
  const list = $('networkList');
  list.replaceChildren();
  if(!networks.length){
    const empty = document.createElement('div');
    empty.className = 'empty';
    empty.textContent = 'No networks found. Check that the source hotspot is enabled and using 2.4 GHz, then scan again.';
    list.appendChild(empty);
    return;
  }
  networks.forEach(net => {
    const button = document.createElement('button');
    button.className = 'network';
    const left = document.createElement('div');
    const name = document.createElement('div');
    name.className = 'netname';
    name.textContent = net.ssid;
    const meta = document.createElement('div');
    meta.className = 'netmeta';
    meta.textContent = (net.secure ? 'Secured network' : 'Open network') + ' · ' + net.rssi + ' dBm · Ch ' + net.channel;
    left.append(name, meta);
    const right = document.createElement('div');
    right.className = 'netright';
    right.textContent = net.secure ? '▣  Select' : '◇  Select';
    button.append(left, right);
    button.addEventListener('click', () => chooseNetwork(net.ssid, !!net.secure, Number(net.channel) || 0));
    list.appendChild(button);
  });
}

function chooseNetwork(ssid, secure, channel){
  chosenSSID = ssid;
  chosenSecure = secure;
  chosenChannel = channel || 0;
  $('selectedNetwork').textContent = ssid;
  $('wifiPassword').value = '';
  stopConnectionPolling();
  connectionUiState = 'idle';
  $('connectButton').disabled = false;
  $('connectButton').textContent = 'Connect';
  $('connectError').textContent = 'Enter the password. This dialog stays open until the connection is confirmed.';
  $('wifiPassword').style.display = secure ? 'block' : 'none';
  $('passwordLabel').style.display = secure ? 'block' : 'none';
  $('passwordNotice').textContent = secure ? 'Enter the password for this network.' : 'This network is open; no password is required.';
  hideModal('wifiModal');
  showModal('passwordModal');
  if(secure) $('wifiPassword').focus();
}

async function submitConnection(){
  const password = chosenSecure ? $('wifiPassword').value : '';
  if(chosenSecure && (password.length < 8 || password.length > 63)){
    $('connectError').textContent = 'Enter a password between 8 and 63 characters.';
    return;
  }
  $('connectButton').disabled = true;
  $('connectButton').textContent = 'Connecting…';
  $('connectError').textContent = 'Request accepted. The ESP32 is joining ' + chosenSSID + '. The dialog will stay open while it checks the connection.';
  connectionUiState = 'connecting';
  try{
    const body = 'ssid=' + encodeURIComponent(chosenSSID) + '&password=' + encodeURIComponent(password) + '&channel=' + encodeURIComponent(chosenChannel);
    const r = await fetch('/api/connect', {
      method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body
    });
    const data = await r.json();
    if(!r.ok || !data.ok) throw new Error(data.error || 'Connection request failed');
    startConnectionPolling();
    $('heroText').textContent = 'Trying to connect to ' + chosenSSID + '. The password dialog will close only after the ESP32 confirms the connection.';
  }catch(e){
    $('connectError').textContent = e.message;
    $('connectButton').disabled = false;
    $('connectButton').textContent = 'Try again';
  }
}

async function manualReconnect(){
  try{
    await fetch('/api/reconnect', {method:'POST'});
    refreshAll();
  }catch(e){}
}

async function clearLogs(){
  try{ await fetch('/api/clear', {method:'POST'}); lastLogJSON=''; loadLogs(); }catch(e){}
}

async function loadLogs(){
  try{
    const r = await fetch('/api/logs', {cache:'no-store'});
    const data = await r.json();
    const signature = JSON.stringify(data);
    if(signature === lastLogJSON) return;
    lastLogJSON = signature;
    const box = $('logs');
    box.replaceChildren();
    if(!data.length){
      const empty = document.createElement('div'); empty.className='empty'; empty.textContent='No events yet.'; box.appendChild(empty); return;
    }
    data.forEach(line => { const div=document.createElement('div'); div.className='logline'; div.textContent=line; box.appendChild(div); });
    box.scrollTop = box.scrollHeight;
  }catch(e){}
}

async function refreshAll(){
  try{
    const r = await fetch('/api/status', {cache:'no-store'});
    const s = await r.json();
    $('upState').textContent = s.state;
    $('upState').className = 'value ' + (s.connected ? 'good' : (s.hasCredentials ? 'amber' : 'bad'));
    $('upSSID').textContent = s.connected ? ('Connected to ' + s.ssid) : (s.hasCredentials ? ('Trying: ' + s.targetSSID) : 'Choose a source hotspot');
    $('headerState').textContent = s.connected ? 'Upstream connected' : (s.hasCredentials ? 'Reconnecting' : 'Setup required');
    $('stateDot').className = 'dot ' + (s.connected ? 'good' : (s.hasCredentials ? '' : 'bad'));
    $('heroText').textContent = s.connected ? ('Upstream Wi-Fi connected to ' + s.ssid + '. Manage your repeater below.') : (s.hasCredentials ? ('Reconnecting to ' + s.targetSSID + '. The ESP32 dashboard remains online.') : 'Connect the ESP32 to your phone hotspot or another 2.4 GHz Wi-Fi network.');
    $('apSSID').textContent = s.apSSID;
    $('natState').textContent = s.natActive ? 'ACTIVE' : (s.natSupported ? 'INACTIVE' : 'UNAVAILABLE');
    $('natState').className = 'value ' + (s.natActive ? 'good' : 'amber');
    $('natInfo').textContent = s.natSupported ? 'NAPT API available; check connection' : 'NAPT available in this Core 4 build; check active status';
    $('rssi').textContent = s.connected ? (s.rssi + ' dBm') : '—';
    $('clients').textContent = s.clients;
    $('uptime').textContent = s.uptime;
    $('staIP').textContent = s.staIP;
    $('gateway').textContent = 'Gateway: ' + s.gateway;
    $('apIP').textContent = s.apIP;
    $('heap').textContent = (s.freeHeap / 1024).toFixed(1) + ' KB';
    $('tx').textContent = s.txPower;
    $('attempts').textContent = s.attempts;
    $('apChannel').textContent = 'Channel ' + s.apChannel;
  }catch(e){
    $('headerState').textContent = 'Reconnecting to repeater…';
    $('stateDot').className = 'dot';
    $('heroText').textContent = 'The Wi-Fi link to the repeater was interrupted. Reconnect your phone to ESP32-Repeater; this page will update automatically when it is back.';
  }
  loadLogs();
}

window.addEventListener('online', () => refreshAll());
document.addEventListener('visibilitychange', () => { if (!document.hidden) refreshAll(); });

refreshAll();
setInterval(refreshAll, 2500);
</script>
</body>
</html>
)ESPHTML";

// -----------------------------------------------------------------------------
// HTTP API / DASHBOARD HANDLERS
// -----------------------------------------------------------------------------

String uptimeString() {
  const uint32_t seconds = (millis() - bootMillis) / 1000UL;
  char text[32];
  snprintf(text, sizeof(text), "%lud %02lu:%02lu:%02lu",
           (unsigned long)(seconds / 86400UL),
           (unsigned long)((seconds / 3600UL) % 24UL),
           (unsigned long)((seconds / 60UL) % 60UL),
           (unsigned long)(seconds % 60UL));
  return String(text);
}

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", DASHBOARD_HTML);
}

void handlePortalProbe() {
  // An HTML response instead of the OS's expected tiny success response
  // signals that a captive portal login page is available.
  server.send_P(200, "text/html; charset=utf-8", DASHBOARD_HTML);
}

void handleNotFound() {
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Location", "http://192.168.77.1/");
  server.send(302, "text/plain", "Open ESP Repeater dashboard");
}

void handleStatus() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  String state = connected ? "CONNECTED" :
                 (haveCredentials ? (hasEverConnected ? "RECONNECTING" : "CONNECTING") : "NOT CONFIGURED");

  String json;
  json.reserve(700);
  json = "{";
  json += "\"connected\":" + String(connected ? "true" : "false");
  json += ",\"hasCredentials\":" + String(haveCredentials ? "true" : "false");
  json += ",\"state\":\"" + state + "\"";
  json += ",\"ssid\":\"" + jsonEscape(connected ? WiFi.SSID() : lastConnectedSSID) + "\"";
  json += ",\"targetSSID\":\"" + jsonEscape(selectedSSID) + "\"";
  json += ",\"apSSID\":\"" + String(AP_SSID) + "\"";
  const String stationIP = connected ? WiFi.localIP().toString() : String("--");
  const String stationGateway = connected ? WiFi.gatewayIP().toString() : String("--");
  json += ",\"staIP\":\"" + stationIP + "\"";
  json += ",\"gateway\":\"" + stationGateway + "\"";
  json += ",\"apIP\":\"" + WiFi.softAPIP().toString() + "\"";
  const uint8_t activeChannel = connected ? WiFi.channel() : currentAPChannel;
  json += ",\"apChannel\":" + String(activeChannel);
  json += ",\"rssi\":" + String(connected ? WiFi.RSSI() : -127);
  json += ",\"clients\":" + String(WiFi.softAPgetStationNum());
  json += ",\"uptime\":\"" + uptimeString() + "\"";
  json += ",\"freeHeap\":" + String(ESP.getFreeHeap());
  json += ",\"attempts\":" + String(reconnectAttempts);
  json += ",\"txPower\":\"19.5 dBm requested; HT20\"";
#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 4)
  json += ",\"natSupported\":true";
#else
  json += ",\"natSupported\":false";
#endif
  json += ",\"natActive\":" + String(natActive ? "true" : "false");
  json += "}";

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleConnectionStatus() {
  const char *state = "idle";
  String message = "No connection attempt is active.";
  switch (connectionDialogState) {
    case CONNECT_DIALOG_CONNECTING:
      state = "connecting";
      message = "Connecting to " + candidateSSID + ". Waiting for the access point and IP address…";
      break;
    case CONNECT_DIALOG_RECONNECTING:
      state = "reconnecting";
      message = "Connection is weak or the access point is temporarily unavailable. Reconnecting to " + candidateSSID + "…";
      break;
    case CONNECT_DIALOG_WRONG_PASSWORD:
      state = "wrong_password";
      message = "Authentication failed. The password may be incorrect. Check it and enter another password.";
      if (candidateHandshakeTimeouts >= 3) {
        message = "Repeated authentication handshakes failed. The password may be incorrect; weak signal can also cause this. Check the password and try again.";
      }
      break;
    case CONNECT_DIALOG_CONNECTED:
      state = "connected";
      message = "Connected successfully to " + candidateSSID + ". Credentials saved.";
      break;
    default:
      if (pendingConnection) {
        state = "connecting";
        message = "Preparing to connect to the selected Wi-Fi network…";
      }
      break;
  }

  String json = "{";
  json += "\"state\":\"" + String(state) + "\"";
  json += ",\"message\":\"" + jsonEscape(message) + "\"";
  json += ",\"ssid\":\"" + jsonEscape(candidateSSID) + "\"";
  json += ",\"retryCount\":" + String(candidateRetryCount);
  json += ",\"connected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false");
  json += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleLogs() {
  String json = "[";
  json.reserve(2200);
  for (uint8_t i = 0; i < logCount; i++) {
    const uint8_t index = (uint8_t)((logHead + LOG_CAPACITY - logCount + i) % LOG_CAPACITY);
    if (i) json += ",";
    json += "\"" + jsonEscape(eventLog[index]) + "\"";
  }
  json += "]";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleConnect() {
  String ssid = server.arg("ssid");
  String password = server.arg("password");
  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid SSID or password length\"}");
    return;
  }
  if (password.length() > 0 && password.length() < 8) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Password must be at least 8 characters for WPA/WPA2 networks\"}");
    return;
  }
  if (scanInProgress) {
    server.send(409, "application/json", "{\"ok\":false,\"error\":\"Wait for the Wi-Fi scan to finish\"}");
    return;
  }

  int requestedChannel = server.arg("channel").toInt();
  if (requestedChannel < 1 || requestedChannel > 13) requestedChannel = 0;

  pendingSSID = ssid;
  pendingPassword = password;
  pendingChannel = (uint8_t)requestedChannel;
  pendingConnection = true;
  pendingConnectionAt = millis() + 1200UL;

  addLog("Wi-Fi selection accepted: " + ssid);
  server.send(202, "application/json", "{\"ok\":true,\"message\":\"Connection attempt queued\"}");
}

void handleReconnect() {
  if (candidateConnectionActive) {
    server.send(409, "application/json", "{\"ok\":false,\"error\":\"A selected Wi-Fi connection is still being checked\"}");
    return;
  }
  if (!haveCredentials) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"No saved Wi-Fi network\"}");
    return;
  }
  reconnectSavedNetwork(true);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleForget() {
  pendingConnection = false;
  pendingSSID = "";
  pendingPassword = "";
  candidateConnectionActive = false;
  candidatePassword = "";
  candidateRetryAt = 0;
  connectionDialogState = CONNECT_DIALOG_IDLE;
  WiFi.disconnect(false);
  if (natActive) setNAT(false);
  upstreamWasConnected = false;
  natActive = false;
  eraseCredentials();
  portalMode = true;
  addLog("Saved upstream Wi-Fi forgotten");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleClearLogs() {
  logHead = 0;
  logCount = 0;
  addLog("Event log cleared");
  server.send(200, "application/json", "{\"ok\":true}");
}

void startWebServer() {
  server.on("/", HTTP_GET, handleRoot);

  // Captive-check endpoints used by common mobile and desktop systems.
  server.on("/generate_204", HTTP_GET, handlePortalProbe);
  server.on("/gen_204", HTTP_GET, handlePortalProbe);
  server.on("/hotspot-detect.html", HTTP_GET, handlePortalProbe);
  server.on("/library/test/success.html", HTTP_GET, handlePortalProbe);
  server.on("/connecttest.txt", HTTP_GET, handlePortalProbe);
  server.on("/ncsi.txt", HTTP_GET, handlePortalProbe);
  server.on("/fwlink", HTTP_GET, handlePortalProbe);

  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/connect/status", HTTP_GET, handleConnectionStatus);
  server.on("/api/logs", HTTP_GET, handleLogs);
  server.on("/api/scan", HTTP_POST, handleScanStart);
  server.on("/api/scan/results", HTTP_GET, handleScanResults);
  server.on("/api/connect", HTTP_POST, handleConnect);
  server.on("/api/reconnect", HTTP_POST, handleReconnect);
  server.on("/api/forget", HTTP_POST, handleForget);
  server.on("/api/clear", HTTP_POST, handleClearLogs);
  server.onNotFound(handleNotFound);
  server.begin();
  addLog("Web dashboard started on port 80");
}

// -----------------------------------------------------------------------------
// ACCESS POINT CLIENT MONITOR
// -----------------------------------------------------------------------------

void monitorAPClients() {
  const uint8_t clients = WiFi.softAPgetStationNum();
  if (clients != previousAPClientCount) {
    if (clients > previousAPClientCount) {
      addLog("Device connected to repeater AP; clients: " + String(clients));
    } else {
      addLog("Device disconnected from repeater AP; clients: " + String(clients));
    }
    previousAPClientCount = clients;
  }
}

// -----------------------------------------------------------------------------
// DEFERRED CONNECTION REQUEST
// -----------------------------------------------------------------------------

void processPendingConnection() {
  if (!pendingConnection) return;
  if ((int32_t)(millis() - pendingConnectionAt) < 0) return;

  pendingConnection = false;
  String ssid = pendingSSID;
  String password = pendingPassword;
  uint8_t channel = pendingChannel;
  pendingSSID = "";
  pendingPassword = "";
  pendingChannel = 0;

  beginCandidateConnection(ssid, password, channel);
  password = "";
}

// -----------------------------------------------------------------------------
// SETUP / LOOP
// -----------------------------------------------------------------------------

void setup() {
  bootMillis = millis();

  addLog("ESP32 repeater booting");
  loadSavedCredentials();

  // Hostname must be set before starting the Wi-Fi interfaces in core 4.x.
  WiFi.setHostname("ESP-Repeater");
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false); // Reconnect policy is controlled below with backoff.
  WiFi.mode(WIFI_AP_STA);
  applyMaximumTransmitPower();

  if (!WiFi.softAPConfig(AP_IP, AP_GATEWAY, AP_SUBNET)) {
    addLog("Access point IP configuration failed");
  }

  const uint8_t bootChannel = (haveCredentials && savedCredentials.channel >= 1 && savedCredentials.channel <= 13)
                                ? savedCredentials.channel : AP_CHANNEL;
  currentAPChannel = bootChannel;
  if (WiFi.softAP(AP_SSID, AP_PASSWORD, bootChannel, 0, AP_MAX_CLIENTS)) {
    addLog("Repeater access point started: " + String(AP_SSID));
    addLog("Dashboard: http://192.168.77.1/");
  } else {
    addLog("Repeater access point failed to start");
  }

  applyRadioSettings();

  mdnsStarted = MDNS.begin(MDNS_HOST);
  if (mdnsStarted) {
    MDNS.addService("http", "tcp", 80);
    addLog("mDNS address: http://esprepeater.local/");
  } else {
    addLog("mDNS startup failed");
  }

  configureAPDHCPDNS();
  // Core 4.x / ESP-IDF 5.4+ can advertise the captive-portal URI in DHCP.
  // Phones that support this option may open their captive-portal assistant.
  if (WiFi.AP.enableDhcpCaptivePortal()) {
    addLog("DHCP captive-portal URL advertised");
  } else {
    addLog("DHCP captive-portal option unavailable; probe/DNS fallback active");
  }
  startDNSProxy();
  startWebServer();
  WiFi.onEvent(onWiFiEvent);
  previousAPClientCount = WiFi.softAPgetStationNum();

  if (haveCredentials) {
    portalMode = true;
    addLog("Starting saved upstream Wi-Fi connection");
    // The AP was started on the last saved upstream channel at boot.
    applyRadioSettings();
    WiFi.begin(savedCredentials.ssid, savedCredentials.password);
    lastReconnectAttempt = millis();
  } else {
    portalMode = true;
    addLog("Setup required: choose an upstream Wi-Fi network");
  }
}

void loop() {
  server.handleClient();
  processPendingConnection();
  processDNSProxy();
  processWiFiEvents();

  // Release the scan guard once the asynchronous scan has completed, even if
  // the phone closed its setup page before fetching the results.
  if (scanInProgress && WiFi.scanComplete() != -1) {
    scanInProgress = false;
  }

  maintainUpstreamConnection();
  maintainCandidateConnection();

  const uint32_t now = millis();
  if ((uint32_t)(now - lastStatusCheck) >= STATUS_INTERVAL_MS) {
    lastStatusCheck = now;
    monitorAPClients();
  }

  delay(2);
}
