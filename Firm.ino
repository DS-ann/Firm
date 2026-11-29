
#include <WiFi.h>
#include <Network.h>

// =====================================
// ORIGINAL PHONE HOTSPOT (UPSTREAM)
// =====================================
const char* SOURCE_SSID = "POCO5956";
const char* SOURCE_PASSWORD = "debarghya";

// =====================================
// NEW ESP32 WIFI NETWORK
// =====================================
const char* REPEATER_SSID = "ESP32-Repeater";
const char* REPEATER_PASSWORD = "12345678";

// =====================================
// ESP32 ACCESS POINT NETWORK
// =====================================
IPAddress AP_IP(192, 168, 77, 1);
IPAddress AP_GATEWAY(192, 168, 77, 1);
IPAddress AP_SUBNET(255, 255, 255, 0);

IPAddress AP_LEASE_START(192, 168, 77, 2);
IPAddress AP_DNS(8, 8, 8, 8);

// =====================================
// WIFI EVENTS
// =====================================
void onWiFiEvent(arduino_event_id_t event) {

  switch (event) {

    // Original phone hotspot connected
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:

      Serial.println("\nUPSTREAM CONNECTED!");

      Serial.print("Source IP: ");
      Serial.println(WiFi.localIP());

      Serial.print("Gateway: ");
      Serial.println(WiFi.gatewayIP());

      // Enable NAT for ESP32 hotspot clients
      if (WiFi.AP.enableNAPT(true)) {
        Serial.println("NAT ENABLED!");
        Serial.println("Internet sharing is ready.");
      } else {
        Serial.println("ERROR: NAT could not be enabled!");
      }

      break;

    // Original hotspot disconnected
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:

      Serial.println("Source WiFi disconnected!");
      WiFi.AP.enableNAPT(false);

      break;

    // ESP32 hotspot started
    case ARDUINO_EVENT_WIFI_AP_START:

      Serial.println("ESP32 hotspot started!");

      break;

    // A device connected to ESP32
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:

      Serial.println("A device connected to ESP32!");

      break;

    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:

      Serial.println("A device disconnected!");

      break;

    default:
      break;
  }
}

// =====================================
// SETUP
// =====================================
void setup() {

  Serial.begin(115200);
  delay(1000);

  Serial.println("\n==============================");
  Serial.println(" ESP32 WIFI REPEATER");
  Serial.println("==============================");

  // Initialize network manager
  Network.begin();

  // Register WiFi events
  Network.onEvent(onWiFiEvent);

  // Enable automatic reconnection
  WiFi.setAutoReconnect(true);

  // =================================
  // START ESP32 ACCESS POINT
  // =================================

  WiFi.AP.begin();

  WiFi.AP.config(
    AP_IP,
    AP_GATEWAY,
    AP_SUBNET,
    AP_LEASE_START,
    AP_DNS
  );

  if (WiFi.AP.create(
        REPEATER_SSID,
        REPEATER_PASSWORD
      )) {

    Serial.println("\nESP32 HOTSPOT STARTED!");

    Serial.print("SSID: ");
    Serial.println(REPEATER_SSID);

    Serial.print("IP: ");
    Serial.println(AP_IP);

  } else {

    Serial.println("ERROR: Could not start hotspot!");
    return;
  }

  // =================================
  // CONNECT TO PHONE HOTSPOT
  // =================================

  Serial.println("\nConnecting to phone hotspot...");

  WiFi.begin(
    SOURCE_SSID,
    SOURCE_PASSWORD
  );
}

// =====================================
// MAIN LOOP
// =====================================
void loop() {

  delay(1000);

}
