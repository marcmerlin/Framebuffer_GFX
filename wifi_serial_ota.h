#ifndef WIFI_SERIAL_OTA_H
#define WIFI_SERIAL_OTA_H

#ifdef ESP32
#define NVRAM
#endif

// This is limited to 10 Wifi Clients by the arduino Wifi Core but defaults to 4
#define MAX_SLAVES 10
#define AP_MAX_CLIENTS 10

// May make things more stable but costs more power
// In my testing on a bit network, the slave can miss the master broadcasts
// while it's sleeping
#define WIFINOSLEEP

#define WAVESHARE_MASTER_PIN 7  // top left, client/slave mode after client to WIFI_SSID fails
#define WAVESHARE_FORCEAP_PIN 9 // below pin8, force creating AP even when WIFI_SSID is there

#if __has_include("wifi_secrets.h")
    #include "wifi_secrets.h"
#else
    #pragma message "wifi_secrets.h missing, you won't like the defaults :)"
#endif

#if !defined(WIFI_SSID)
    #error "please define WIFI vars by #define or in wifi_secrets.h"
#endif

// you define WIFI_HOSTNAME before doing #include "wifi_serial_ota.h"
// Also define WIFI_SSID and WIFI_PASSWORD before you include
// However, this is now only left in case you want to rip out EEPROM support
// as hostname is stored in EEPROM so it can be changed at runtime on each device
#ifndef WIFI_HOSTNAME
#define WIFI_HOSTNAME "CHANGEME WIFI_HOSTNAME"
#endif

#ifndef WIFI_OTA_PWD
#define WIFI_OTA_PWD "CHANGEME"
#endif

#ifndef WIFI_BEACON_ID
#define WIFI_BEACON_ID "BKCHANGEME" // Max 11 chars
#endif

#ifndef TELNET_PORT
#define TELNET_PORT 23
#endif

#ifndef WIFI_SSID
#define WIFI_SSID "yourhomewifi"
#endif

#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "youwifipwd"
#endif

#ifndef WIFI_AP_SSID
#define WIFI_AP_SSID "LED"
#endif

#ifndef WIFI_AP_PASSWORD
#define WIFI_AP_PASSWORD "Ledpassword"
#endif

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)

#ifndef WIFI_AP_CHANNEL
#define WIFI_AP_CHANNEL 1
#endif
#pragma message ("AP Channel set to: " TOSTRING(WIFI_AP_CHANNEL))

volatile bool wifi_network_stable = false;


// Cross-platform WiFi/UDP headers for GenericSerialSplitter:
// - ESP8266 uses <ESP8266WiFi.h> (no <WiFi.h>) + WiFiUDP.
// - ESP32 Arduino Core 3.x uses NetworkUDP (<NetworkUdp.h>); Core 2.x uses WiFiUDP (<WiFiUdp.h>).
// - RP2040/RP2350 (arduino-pico) and Arduino mbed/generic WiFi cores use <WiFi.h> + WiFiUDP.
#if defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <WiFiUdp.h>
  using SplitterUDP = WiFiUDP;
#elif defined(ESP32)
  #include <WiFi.h>
  #include <esp_timer.h>
  #if __has_include(<NetworkUdp.h>)
    #include <NetworkUdp.h>
    using SplitterUDP = NetworkUDP;
  #else
    #include <WiFiUdp.h>
    using SplitterUDP = WiFiUDP;
  #endif
#else
  #include <WiFi.h>
  #include <WiFiUdp.h>
  using SplitterUDP = WiFiUDP;
#endif
/// used for EVERY_N_SECONDS
#include "FastLED.h"
String get_hostname();

// Enable non-blocking USB CDC backpressure protection ONLY on targets whose USB CDC
// driver has a real availableForWrite() and a non-blocking operator bool():
// - ESP32 HWCDC / USBCDC (ARDUINO_USB_CDC_ON_BOOT): prevents blocking when host closes port.
// - RP2040/RP2350 Pico SDK SerialUSB: prevents 1s busy-wait in SerialUSB::write() when DTR=1 & host stops reading.
// - Adafruit TinyUSB (USE_TINYUSB): prevents infinite hang in Adafruit_USBD_CDC::write() when DTR=1 & host stops reading.
// Explicitly EXCLUDED on:
// - Hardware UART targets (ESP32 UART0, ESP8266, RP2040 NO_USB): UART clocks out in hardware regardless of host.
// - Arduino mbed (PluggableUSBSerial): inherits Print::availableForWrite()==0 (would drop 100% of output!),
//   its operator bool() calls delay(1), and its write() already checks connected() natively.
#if (defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT) || \
    (defined(ARDUINO_ARCH_RP2040) && !defined(NO_USB) && !defined(DISABLE_USB_SERIAL)) || \
    defined(USE_TINYUSB)
  #define SPLITTER_USB_CDC_FLOWCTRL 1
#endif

// ####################################################################
// Serial network splitter. Anything below here will get network serial
// ####################################################################

template <typename T>
class GenericSerialSplitter : public Stream {
private:
  T* hw;
  WiFiServer* server;
  WiFiClient client;
  bool serverStarted = false; 
  SplitterUDP udpServer;
  bool udpStarted = false;
  uint16_t udpPort;
  
  // Cooldown timer to prevent UDP polling from starving the network stack
  unsigned long lastUdpCheck = 0;
  const unsigned long UDP_COOLDOWN_MS = 100; // 10Hz limit
#ifdef SPLITTER_USB_CDC_FLOWCTRL
  int txBufMax = 0;
  unsigned long txStalledUntilMs = 0;
#endif

  void printConnectBanner() {
    #if defined(ESP32)
      int64_t us = esp_timer_get_time();
      uint64_t total_mins = (us > 0) ? ((uint64_t)us / 60000000ULL) : 0;
    #else
      uint64_t total_mins = (uint64_t)millis() / 60000ULL;
    #endif
    unsigned long days  = (unsigned long)(total_mins / 1440ULL);
    unsigned int  hours = (unsigned int)((total_mins / 60ULL) % 24ULL);
    unsigned int  mins  = (unsigned int)(total_mins % 60ULL);
    #ifdef NVRAM
      String host = get_hostname();
      const char *host_str = host.c_str();
    #else
      const char *host_str = WIFI_HOSTNAME;
    #endif
    char banner[192];
    snprintf(banner, sizeof(banner),
             "\r\n--- Connected to Serial Splitter (%s) ---\r\n"
             "Built: " __DATE__ " " __TIME__ " | Uptime: %02lu:%02u:%02u (dd:hh:mm)\r\n",
             host_str, days, hours, mins);
    client.print(banner);
  }

public:
  GenericSerialSplitter(T& hardwareSerial, uint16_t port = 23) {
    hw = &hardwareSerial;
    server = new WiFiServer(port);
    udpPort = port;
  }

  // Pass the initialization through to the underlying serial interface
  void begin(unsigned long baud) {
    // ESP32 HardwareSerial (must be set BEFORE begin()) and HWCDC support setTxBufferSize().
    // ESP32 TinyUSB (USB_SERIAL_IS_DEFINED), RP2040/RP2350, ESP8266, and mbed do NOT have setTxBufferSize().
    #if defined(ESP32) && !defined(USB_SERIAL_IS_DEFINED)
      hw->setTxBufferSize(4096);
    #endif
    hw->begin(baud);
    // ESP32 USB CDC only (HWCDC & USBCDC): setTxTimeoutMs(0) prevents 2s stalls
    // (20 * tx_timeout_ms in HWCDC::write()) and per-char cdc0_write_char() debug-log
    // stalls when USB is plugged in with no host terminal reading.
    // Other cores (RP2040/RP2350, ESP8266, mbed) do not have setTxTimeoutMs(); on RP2040/RP2350
    // and USE_TINYUSB, SPLITTER_USB_CDC_FLOWCTRL avoids their blocking write() loops instead.
    // NOTE: With setTxTimeoutMs(0), NEVER call HWCDC::flush() — in Core 3.x it sees
    // tries == 0 and calls flushTXBuffer(NULL, 0), wiping all unsent TX bytes!
    #if defined(ESP32) && defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
      hw->setTxTimeoutMs(0);
    #endif
    #ifdef SPLITTER_USB_CDC_FLOWCTRL
      txBufMax = hw ? hw->availableForWrite() : 0;
    #endif
  }

    // Boolean operator so "if (Serial)" and "while (!Serial)" evaluate cleanly
  operator bool() const {
    return hw ? (bool)(*hw) : false;
  }

  void restart() {
    // Use hw->println() instead of global Serial: this class is defined before `#define Serial Splitter`
    // and may wrap Serial1 or compile on builds where global Serial is disabled (e.g. RP2040 NO_USB).
    if (hw) hw->println("Inside SerialSplitter.restart()");
    if (serverStarted) {
      // ESP32 & arduino-pico (RP2040/RP2350) have WiFiServer::end();
      // ESP8266 2.5.x only has stop()/close(); Arduino mbed MbedServer has neither.
      #if defined(ESP32) || defined(ARDUINO_ARCH_RP2040)
        server->end();
      #elif defined(ESP8266)
        server->stop();
      #endif
        serverStarted = false;
        if (hw) hw->println("SerialSplitter.restart(): end Splitter");
    }
    if (client) {
        client.stop();
        if (hw) hw->println("SerialSplitter.restart(): stop client");
    }
    if (udpStarted) {
        udpServer.stop(); 
        udpStarted = false;
    }
  }

  void handle() {
    // ESP32, arduino-pico (RP2040/RP2350), and ESP8266 all provide WiFi.getMode() with WIFI_AP/WIFI_AP_STA.
    // Generic Arduino WiFi cores (mbed, WiFiNINA, WiFiS3) lack getMode() and signal SoftAP via WL_AP_LISTENING.
    #if defined(ESP32) || defined(ARDUINO_ARCH_RP2040) || defined(ESP8266)
    if (WiFi.status() != WL_CONNECTED && WiFi.getMode() != WIFI_AP && WiFi.getMode() != WIFI_AP_STA) {
        return; 
    }
    #else
    if (WiFi.status() != WL_CONNECTED
    #ifdef WL_AP_LISTENING
        && WiFi.status() != WL_AP_LISTENING
    #endif
    ) {
        return;
    }
    #endif

    if (!serverStarted) {
        if (hw) hw->println("SerialSplitter: (re)start");
        server->begin();
        serverStarted = true;
    }

    // Enabling this in the past caused it to eat UDP broadcast from the master
    // hopefully UDP_COOLDOWN_MS will fix this and allow enabling safely
    if (!udpStarted) {
        if (hw) hw->println("SerialSplitter: (re)start UDP");
        if (udpServer.begin(udpPort)) {
            udpStarted = true;
        }
    }

    // Accept incoming TCP client:
    // - ESP32 3.x & arduino-pico (RP2040/RP2350): hasClient() + accept() (available() is deprecated) + setNoDelay().
    // - ESP8266 2.5.x: hasClient() + available() (no accept()) + setNoDelay().
    // - Arduino mbed / WiFiNINA / WiFiS3: standard available() only (no hasClient(), accept(), or setNoDelay()).
    #if defined(ESP32) || defined(ARDUINO_ARCH_RP2040)
    if (server->hasClient()) {
      if (!client || !client.connected()) {
        if (client) client.stop();
        client = server->accept(); 
	// Prevent 3s blocking stalls if TCP client stops reading, and disable Nagle buffering
        client.setTimeout(0);
        client.setNoDelay(true);
        printConnectBanner();
      } else {
        WiFiClient reject = server->accept();
        reject.stop(); 
      }
    }
    #elif defined(ESP8266)
    if (server->hasClient()) {
      if (!client || !client.connected()) {
        if (client) client.stop();
        client = server->available();
        client.setTimeout(0);
        client.setNoDelay(true);
        printConnectBanner();
      } else {
        WiFiClient reject = server->available();
        reject.stop();
      }
    }
    #else
    WiFiClient incoming = server->available();
    if (incoming) {
      if (!client || !client.connected()) {
        if (client) client.stop();
        client = incoming;
        client.setTimeout(0);
        printConnectBanner();
      } else {
        incoming.stop();
      }
    }
    #endif
  }

  // --- STREAM/PRINT OUTPUT OVERRIDES ---
  
  // Omit `override`: ESP8266 2.5.x Print has no virtual availableForWrite(), so `override` fails to compile there;
  // omitting it still overrides virtual Print::availableForWrite() on ESP32, RP2040/RP2350, and ArduinoCore-API/mbed.
  int availableForWrite() {
    return hw ? hw->availableForWrite() : 0;
  }

  // Pull in Print::write(const char*) and other overloads hidden by overriding write(uint8_t) / write(const uint8_t*, size_t)
  using Print::write;

  size_t write(uint8_t c) override {
    return write(&c, 1);
  }

  size_t write(const uint8_t *buffer, size_t size) override {
    if (!buffer || size == 0) return 0;
    if (hw) {
      #ifdef SPLITTER_USB_CDC_FLOWCTRL
      size_t sent = 0;
      while (sent < size) {
        size_t rem = size - sent;
        // Keep short writes (<= 32B, e.g. "\r\n|D:326\r\n") atomic in one buffer write
        // while staying safely below 64B TinyUSB CDC FIFOs (e.g. STM32 FS)
        int need = (rem <= 32) ? (int)rem : 1;
        int avail = hw->availableForWrite();
        if (avail > txBufMax) txBufMax = avail;
        if (avail < need && *hw && (int32_t)(millis() - txStalledUntilMs) >= 0) {
          int prev_avail = avail;
          unsigned long waitStart = micros();
          while (hw->availableForWrite() <= prev_avail && (micros() - waitStart) < 3000) {
            delayMicroseconds(50);
            #ifdef USE_TINYUSB
            // Adafruit_USBD_CDC::availableForWrite() does not pump TinyUSB (unlike RP2040 SerialUSB
            // which calls tud_task(), or ESP32 HWCDC which is ISR-driven), so yield() is required here.
            yield();
            #endif
          }
          avail = hw->availableForWrite();
          if (avail > txBufMax) txBufMax = avail;
          if (avail <= prev_avail) {
            // Host did not pick up a 1ms USB FS packet within 3ms: pause waiting for 50ms
            txStalledUntilMs = millis() + 50;
          }
        }
        if (avail <= 0) break;
        size_t chunk = (size_t)avail < rem ? (size_t)avail : rem;
        hw->write(buffer + sent, chunk);
        sent += chunk;
        if (!(*hw) || (int32_t)(millis() - txStalledUntilMs) < 0) break;
      }
      #else
      hw->write(buffer, size);
      #endif
    }
    if (client && client.connected()) {
      client.write(buffer, size);
    }
    return size;
  }

  // --- STREAM INPUT OVERRIDES (TWO-WAY COMMS) ---

  int available() override { 
    int total = hw ? hw->available() : 0;
    if (client) {
      total += client.available();
    }
    if (udpStarted) {
        // RATE LIMITING: Only check for new UDP packets every 100ms
        if (millis() - lastUdpCheck > UDP_COOLDOWN_MS) {
            lastUdpCheck = millis();
            if (udpServer.available() == 0) {
                udpServer.parsePacket();
            }
        }
        total += udpServer.available();
    }
    return total;
  }

  int read() override { 
    if (client && client.available()) {
      return client.read();
    }
    if (udpStarted && udpServer.available()) {
      return udpServer.read();
    }
    return hw ? hw->read() : -1;
  }

  int peek() override { 
    if (client && client.available()) {
      return client.peek();
    }
    if (udpStarted && udpServer.available()) {
      return udpServer.peek();
    }
    return hw ? hw->peek() : -1;
  }

  void flush() override { 
    if (!hw) return;
    #if defined(HWCDC_SERIAL_IS_DEFINED)
      // Do NOT call hw->flush() on HWCDC: Core 3.x HWCDC::flush() calls
      // flushTXBuffer(NULL, 0) and deletes queued TX data when tx_timeout_ms == 0
      // or when isCDC_Connected() flaps. Wait non-destructively while host drains.
      if (!(*hw) || (int32_t)(millis() - txStalledUntilMs) < 0) return;
      int prev_avail = hw->availableForWrite();
      if (prev_avail > txBufMax) txBufMax = prev_avail;
      unsigned long last_progress = micros();
      while (txBufMax > 0 && prev_avail < txBufMax) {
        delayMicroseconds(100);
        int cur_avail = hw->availableForWrite();
        if (cur_avail > txBufMax) txBufMax = cur_avail;
        if (cur_avail > prev_avail) {
          prev_avail = cur_avail;
          last_progress = micros();
        } else if ((micros() - last_progress) > 3000) {
          txStalledUntilMs = millis() + 50;
          break;
        }
      }
    #else
      // Non-destructive on ESP32 UART0/USBCDC, RP2040/RP2350 SerialUSB/TinyUSB, ESP8266, and mbed
      hw->flush();
    #endif
  }
};

// 2. Instantiate our splitter using decltype(Serial) to automatically match the architecture
GenericSerialSplitter<decltype(Serial)> Splitter(Serial, TELNET_PORT);

// 3. THE HIJACK: Replace the word "Serial" with our Splitter for the rest of this file
#undef Serial
#define Serial Splitter


// ###########################################################################################
// End of Serial hijack, SoftAP Diagnostic & DHCP Management Utilities Start
// ###########################################################################################

#include <OmEspHelpers.h>
#include <esp_wifi.h> // esp_wifi_get_ps
#include <esp_netif.h>
#include <ESPmDNS.h>
#include <mdns.h> 
#include <WiFiMulti.h>
#include <ArduinoOTA.h>

volatile uint8_t wifi_master_slave_forceap = 0;

OmWebServer *WebServer = NULL;
OmWebPages *WebPages = NULL;

// Allows a connected device via serial to feed a remote IP as a 32bit number
IPAddress RPI_IP = IPAddress(0, 0, 0, 0);
// Allows a slave ESP32 to send its IP to be notified of pattern changes
IPAddress Slave_IPs[MAX_SLAVES];
uint8_t slave_ip_count = 0;

bool WIFI_SLAVE_MODE = false;
bool WIFI_FORCEAP_MODE = false;
// is the wifi client/slave connecting to the home test debug network?
// try to connect to the ESP32 AP first
bool WIFI_CLIENT_TESTING_NETWORK = false;
volatile uint32_t send_slave_ip_to_master_tries = 0;
volatile uint32_t lastMasterBootToken = 0;   // Tracked by Slave to detect Master restarts

// UDP portable discovery of slave to find ESP32 master (which in turn sends it back change pattern commands)
#include <NetworkUdp.h>
const uint16_t UDP_DISCOVERY_PORT = 4210;
NetworkUDP udp; // Core 3.x native class type (WiFiUDP is just a typedef of this)
uint32_t masterBootToken = 0;       // Generated by Master at boot
IPAddress Master_IP(0, 0, 0, 0); // Dynamically updated by Slave

// packed is needed to ensure the compiler does not add extra space between elements
#define BEACON_STR_SIZE 12
struct __attribute__((packed)) MasterBeaconPacket {
    char beacon_id[BEACON_STR_SIZE];
    uint32_t boot_token;
};

volatile bool ota_in_progress = false;

void (*wifi_main_page_callback)() = nullptr;
void (*wifi_connect_callback)() = nullptr;

// this may stop udp packets from being processed, turn off when not debugging
// #define WIFI_SNIFFER
#ifdef WIFI_SNIFFER
    // Volatile globals to pass data safely from ISR to the main thread
    volatile bool sniffer_caught_packet = false;
    volatile uint16_t sniffer_packet_len = 0;

    void IRAM_ATTR wifi_sniffer_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
        if (type != WIFI_PKT_DATA) return; 

        wifi_promiscuous_pkt_t *pkt = (wifi_promiscuous_pkt_t *)buf;
        uint8_t *payload = pkt->payload;
        uint16_t len = pkt->rx_ctrl.sig_len;

        // Brute-force search for Port 4210 (0x1072)
        for (uint16_t i = 0; i < len - 1; i++) {
            if (payload[i] == 0x10 && payload[i+1] == 0x72) {
                // NEVER print here. Just capture the state and exit quickly.
                sniffer_packet_len = len;
                sniffer_caught_packet = true;
                break;
            }
        }
    }
#endif


// Local table to track DHCP leases since ESP-IDF v5.1 hides the lwIP table
struct APClient {
    uint8_t mac[6];
    uint32_t ip;
    bool active;
};
APClient ap_clients[16];
volatile bool ap_needs_config = false;

#ifdef NVRAM
uint8_t get_ap_channel();
void set_ap_channel(uint8_t ch);
String get_ap_ssid();
void set_ap_ssid(const String& new_ssid);
String get_beacon_id();
void set_beacon_id(const String& new_id);
#else
inline uint8_t get_ap_channel() { return (uint8_t)WIFI_AP_CHANNEL; }
inline void set_ap_channel(uint8_t ch) {}
inline String get_ap_ssid() { return String(WIFI_AP_SSID); }
inline void set_ap_ssid(const String& new_ssid) {}
inline String get_beacon_id() { return String(WIFI_BEACON_ID).substring(0, BEACON_STR_SIZE - 1); }
inline void set_beacon_id(const String& new_id) {}
#endif

void set_wifi_country_jp() {
    wifi_country_t cur = {};
    esp_err_t err = esp_wifi_get_country(&cur);
    if (err == ESP_ERR_WIFI_NOT_INIT) return;
    if (err == ESP_OK && cur.cc[0] == 'J' && cur.cc[1] == 'P' &&
        cur.schan == 1 && cur.nchan == 14 && cur.policy == WIFI_COUNTRY_POLICY_MANUAL) {
        return;
    }
    wifi_country_t country = {};
    country.cc[0] = 'J';
    country.cc[1] = 'P';
    country.cc[2] = '\0';
    country.schan = 1;
    country.nchan = 14;
    country.max_tx_power = 20;
    country.policy = WIFI_COUNTRY_POLICY_MANUAL;
    err = esp_wifi_set_country(&country);
    if (err == ESP_OK) {
        Serial.println("[WIFI] Country set to JP (ch 1-14, manual policy)");
    } else {
        Serial.printf("[WIFI] esp_wifi_set_country(JP) failed: 0x%x\r\n", err);
    }
}

struct MdnsHostEntry {
    IPAddress ip;
    char hostname[24];
    bool valid;
};
static MdnsHostEntry mdns_host_cache[MAX_SLAVES + 4];

static String extract_ota_hostname(String raw) {
    raw.trim();
    if (raw.endsWith(".local")) {
        raw.remove(raw.length() - 6);
    }
    if (raw.startsWith("NOFLASH-")) {
        raw.remove(0, 8);
    }
    const char *markers[] = { "-Slave-", "-ForceAP-", "-Master-" };
    int cut = -1;
    for (uint8_t i = 0; i < 3; i++) {
        int idx = raw.indexOf(markers[i]);
        if (idx >= 0 && (cut < 0 || idx < cut)) {
            cut = idx;
        }
    }
    if (cut >= 0) {
        raw = raw.substring(0, cut);
    }
    return raw;
}

static String lookup_client_hostname(IPAddress ip) {
    if ((uint32_t)ip == 0) return String("");
    for (uint8_t i = 0; i < (MAX_SLAVES + 4); i++) {
        if (mdns_host_cache[i].valid && mdns_host_cache[i].ip == ip) {
            return String(mdns_host_cache[i].hostname);
        }
    }
    return String("");
}

static void scan_mdns_client_hostnames() {
    if (WIFI_SLAVE_MODE || !wifi_network_stable) return;

    int n = MDNS.queryService("arduino", "tcp");
    Serial.printf("[mDNS] queryService(_arduino._tcp) returned %d\r\n", n);
    if (n <= 0) return;

    static uint8_t next_evict = 0;
    const uint8_t cache_cap = MAX_SLAVES + 4;
    for (int i = 0; i < n; i++) {
        IPAddress addr = MDNS.address(i);
        String raw_host = String(MDNS.hostname(i));
        String host = extract_ota_hostname(raw_host);
        Serial.printf("[mDNS] [%d] IP=%s raw='%s' -> host='%s'\r\n",
                      i, addr.toString().c_str(), raw_host.c_str(), host.c_str());
        if ((uint32_t)addr == 0) continue;
        if (host.length() == 0) continue;

        int target = -1;
        for (uint8_t j = 0; j < cache_cap; j++) {
            if (mdns_host_cache[j].valid && mdns_host_cache[j].ip == addr) {
                target = j;
                break;
            }
            if (!mdns_host_cache[j].valid && target < 0) {
                target = j;
            }
        }
        if (target < 0) {
            target = next_evict;
            next_evict = (next_evict + 1) % cache_cap;
        }
        mdns_host_cache[target].ip = addr;
        strlcpy(mdns_host_cache[target].hostname, host.c_str(), sizeof(mdns_host_cache[target].hostname));
        mdns_host_cache[target].valid = true;
    }
}

void onApEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
    case ARDUINO_EVENT_WIFI_AP_START:
	wifi_network_stable = true;
	ap_needs_config = true;
        // The AP interface is now fully up and running
	// Need |St for serial sync with Pi
	// but this is likely too early ESP32 is not going to be ready for the reply
        Serial.printf("\r\n|Started WIFI AP successfully! IP: %s on channel %d\r\n", WiFi.softAPIP().toString().c_str(), WiFi.channel());
	if (wifi_connect_callback) wifi_connect_callback();
        break;

	case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
	    Serial.printf("[WIFI AP] Hardware STA Connected | MAC: %02X:%02X:%02X:%02X:%02X:%02X | AID: %d\r\n",
			  info.wifi_ap_staconnected.mac[0], info.wifi_ap_staconnected.mac[1],
			  info.wifi_ap_staconnected.mac[2], info.wifi_ap_staconnected.mac[3],
			  info.wifi_ap_staconnected.mac[4], info.wifi_ap_staconnected.mac[5],
			  info.wifi_ap_staconnected.aid);
	    
	    for (int i = 0; i < 16; i++) {
		if (!ap_clients[i].active || memcmp(ap_clients[i].mac, info.wifi_ap_staconnected.mac, 6) == 0) {
		    memcpy(ap_clients[i].mac, info.wifi_ap_staconnected.mac, 6);
		    ap_clients[i].active = true;
		    if (!ap_clients[i].ip) ap_clients[i].ip = 0; 
		    break;
		}
	    }
	    break;

	case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED: {
	    const uint8_t *raw_ip = (const uint8_t*)&info.wifi_ap_staipassigned.ip.addr;
	    Serial.printf("[DHCP SERVER] Lease Assigned | IP: %d.%d.%d.%d\r\n",
			  raw_ip[0], raw_ip[1], raw_ip[2], raw_ip[3]);
	    
	    for (int i = 0; i < 16; i++) {
		if (ap_clients[i].active && memcmp(ap_clients[i].mac, info.wifi_ap_staipassigned.mac, 6) == 0) {
		    ap_clients[i].ip = info.wifi_ap_staipassigned.ip.addr;
		    break;
		}
	    }
	    break;
	}

	case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
	    Serial.printf("[WIFI AP] Hardware STA Disconnected | MAC: %02X:%02X:%02X:%02X:%02X:%02X | AID: %d\r\n",
			  info.wifi_ap_stadisconnected.mac[0], info.wifi_ap_stadisconnected.mac[1],
			  info.wifi_ap_stadisconnected.mac[2], info.wifi_ap_stadisconnected.mac[3],
			  info.wifi_ap_stadisconnected.mac[4], info.wifi_ap_stadisconnected.mac[5],
			  info.wifi_ap_stadisconnected.aid);
	    
	    for (int i = 0; i < 16; i++) {
		if (ap_clients[i].active && memcmp(ap_clients[i].mac, info.wifi_ap_stadisconnected.mac, 6) == 0) {
		    ap_clients[i].active = false;
		    ap_clients[i].ip = 0;
		    break;
		}
	    }
	    break;

	default:
	    break;
    }
}

void configure_short_dhcp_lease() {
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap_netif) {
	esp_netif_dhcps_stop(ap_netif);
	
	uint32_t lease_time = 20; 
	esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_IP_ADDRESS_LEASE_TIME, &lease_time, sizeof(lease_time));
	
	esp_netif_dhcps_start(ap_netif);
	Serial.println(">>>>>>>>>> [DHCP SERVER] Lease time configured to 20 minutes <<<<<<<");
    }
}

void enforce_ap_config() {
    static uint8_t heal_retries = 0;
    static uint8_t last_target_ch = 0;
    static String last_target_ssid = "";
    if (WiFi.getMode() != WIFI_AP && WiFi.getMode() != WIFI_AP_STA) return;
    set_wifi_country_jp();
    uint8_t target_ch = get_ap_channel();
    String target_ssid = get_ap_ssid();
    if (target_ch != last_target_ch || target_ssid != last_target_ssid) {
        heal_retries = 0;
        last_target_ch = target_ch;
        last_target_ssid = target_ssid;
    }

    wifi_config_t ap_conf;
    if (esp_wifi_get_config(WIFI_IF_AP, &ap_conf) != ESP_OK) return;

    char cur_ssid[33];
    size_t cur_len = (ap_conf.ap.ssid_len > 0 && ap_conf.ap.ssid_len <= 32) ? ap_conf.ap.ssid_len : strnlen((const char*)ap_conf.ap.ssid, 32);
    memcpy(cur_ssid, ap_conf.ap.ssid, cur_len);
    cur_ssid[cur_len] = '\0';

    if (ap_conf.ap.max_connection < AP_MAX_CLIENTS || ap_conf.ap.channel != target_ch || target_ssid != cur_ssid) {
        if (heal_retries >= 2) return;
        heal_retries++;
        Serial.printf("\n>>> [AUTO-HEAL] AP ssid='%s' ch=%d max_conn=%d! Re-forcing ssid='%s' ch=%d max_conn=%d...<<<<\r\n",
                      cur_ssid, ap_conf.ap.channel, ap_conf.ap.max_connection, target_ssid.c_str(), target_ch, AP_MAX_CLIENTS);
        WiFi.softAP(target_ssid.c_str(), WIFI_AP_PASSWORD, target_ch, 0, AP_MAX_CLIENTS);

        configure_short_dhcp_lease();
    } else {
        heal_retries = 0;
    }
}


void print_ap_client_table() {
    if (WiFi.getMode() != WIFI_AP && WiFi.getMode() != WIFI_AP_STA) return;

    wifi_sta_list_t wifi_sta_list;
    if (esp_wifi_ap_get_sta_list(&wifi_sta_list) != ESP_OK) return;

    wifi_config_t ap_conf;
    uint8_t max_sta_configured = AP_MAX_CLIENTS;
    if (esp_wifi_get_config(WIFI_IF_AP, &ap_conf) == ESP_OK) {
	enforce_ap_config();
	esp_wifi_get_config(WIFI_IF_AP, &ap_conf);
	max_sta_configured = ap_conf.ap.max_connection;
    }

    uint8_t dhcp_max = 8; 
    
    int active_leases = 0;
    for (int i = 0; i < 16; i++) {
	if (ap_clients[i].active && ap_clients[i].ip != 0) active_leases++;
    }

    int dhcp_slots_left = (int)dhcp_max - active_leases;
    int wifi_slots_left = (int)max_sta_configured - (int)wifi_sta_list.num;

    Serial.println("\r\n============================= AP STATUS =============================");
    Serial.print("Wi-Fi AP channel: ");
    Serial.println(WiFi.channel());
    Serial.printf("Wi-Fi Associated STAs : %d / %d (Slots Available: %d)\r\n",
		  wifi_sta_list.num, max_sta_configured, max(0, wifi_slots_left));
    Serial.printf("Active DHCP IP Leases : %d / %d (Leases Available: %d)\r\n",
		  active_leases, dhcp_max, max(0, dhcp_slots_left));
    Serial.println("---------------------------------------------------------------------");

    for (int i = 0; i < wifi_sta_list.num; i++) {
	wifi_sta_info_t *sta = &wifi_sta_list.sta[i];
	
	char ip_str[16] = "No IP / Pending";
	for (int j = 0; j < 16; j++) {
	    if (ap_clients[j].active && memcmp(sta->mac, ap_clients[j].mac, 6) == 0) {
		if (ap_clients[j].ip != 0) {
		    const uint8_t *raw_ip = (const uint8_t*)&ap_clients[j].ip;
		    snprintf(ip_str, sizeof(ip_str), "%d.%d.%d.%d", raw_ip[0], raw_ip[1], raw_ip[2], raw_ip[3]);
		}
		break;
	    }
	}

	IPAddress sta_ip;
	String hname = sta_ip.fromString(ip_str) ? lookup_client_hostname(sta_ip) : String("(unk)");
	Serial.printf("[%02d] MAC: %02X:%02X:%02X:%02X:%02X:%02X | RSSI: %4d dBm | IP: %-15s | Host: %s\r\n",
		      i + 1,
		      sta->mac[0], sta->mac[1], sta->mac[2], sta->mac[3], sta->mac[4], sta->mac[5],
		      sta->rssi, ip_str, hname.c_str());
    }
    Serial.println("=====================================================================\r\n");
}

// ---------------------------------------------------------------------------
volatile bool slave_ip_sent = false;

void send_slave_ip_to_master() {
    if (!wifi_network_stable) return;
    if (send_slave_ip_to_master_tries > 15) return;
    
    // (uint32_t)Master_IP != 0 mathematically guarantees we never 
    // suffer a TCP lockup trying to connect to an uninitialized IP object.
    if (WIFI_SLAVE_MODE && WiFi.status() == WL_CONNECTED && !slave_ip_sent) {
	if ((uint32_t)Master_IP != 0) {
	    NetworkUDP checkinUdp; // Use a local, transient UDP socket

	    if (checkinUdp.beginPacket(Master_IP, 23)) {
		IPAddress myIP = WiFi.localIP();
		
		
		uint32_t ipNum = ((uint32_t)myIP[0] << 24) | 
				 ((uint32_t)myIP[1] << 16) | 
				 ((uint32_t)myIP[2] << 8)  | 
				  (uint32_t)myIP[3];
				  
		uint64_t payload = (uint64_t)ipNum | 0x100000000ULL;
		String payloadStr = "";
		uint64_t temp = payload;
		while(temp > 0) {
		    payloadStr = (char)('0' + (temp % 10)) + payloadStr;
		    temp /= 10;
		}
		checkinUdp.println(payloadStr);
		checkinUdp.endPacket();
		slave_ip_sent = true;
		Serial.printf("Successfully sent Slave IP %s to Master at %s via UDP\r\n", payloadStr.c_str(), Master_IP.toString().c_str());
	    } else {
		Serial.print("Cannot send slave IP to Master (unknown IP), will retry... ");
		Serial.println(send_slave_ip_to_master_tries);
		send_slave_ip_to_master_tries+=1;
	    }
	}
    }
}

void broadcast_master_presence() {
     if (!WIFI_SLAVE_MODE) {
         if (WiFi.status() == WL_CONNECTED || WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA) {
             bool isAP = (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA);
             
             IPAddress broadcastIP = isAP ? IPAddress(255, 255, 255, 255) : WiFi.broadcastIP();
             
             // Prepare the tagged payload
	     MasterBeaconPacket beacon = {0};
             String beacon_id = get_beacon_id();
             strncpy(beacon.beacon_id, beacon_id.c_str(), sizeof(beacon.beacon_id) - 1);
             beacon.boot_token = masterBootToken;
             
             if (udp.beginPacket(broadcastIP, UDP_DISCOVERY_PORT)) {
                 udp.write((uint8_t*)&beacon, sizeof(beacon));
                 udp.endPacket();
                 EVERY_N_SECONDS(60) {
                    Serial.printf(">>>>>>>>>>>>>>> Master: Sent beacon [ID: %s] %u to %s:%d", beacon.beacon_id, masterBootToken, broadcastIP.toString().c_str(), UDP_DISCOVERY_PORT);
                    if (slave_ip_count > 0) {
                        Serial.print(" (current known Slave IPs: ");
                        for(uint8_t i = 0; i < slave_ip_count; i++) {
                            Serial.print(Slave_IPs[i].toString().c_str());
                            if(i < slave_ip_count - 1) Serial.print(", ");
                        }
                        Serial.println(")");
                    } else {
                       Serial.println(" (slave IPs unknown)");
                    }
                }
             }

             // 2. The robust Unicast Rescue (Required for rebooted slaves)
             for (uint8_t i = 0; i < slave_ip_count; i++) {
                 if (udp.beginPacket(Slave_IPs[i], UDP_DISCOVERY_PORT)) {
                     udp.write((uint8_t*)&beacon, sizeof(beacon));
                     udp.endPacket();
                 }
             }
         }
     }
}

void rebuild_main_page();
void set_wifi_mode(uint8_t msf);
void restart_ota_service();
#ifdef NVRAM
extern void display_iphostname();
void set_hostname(const String& new_id);
void set_nvram_master_slave_forceap(const uint8_t master_slave_forceap);
#endif

bool add_slave_ip(IPAddress incoming_ip) {
    if ((uint32_t)incoming_ip == 0) return false;
    for (uint8_t i = 0; i < slave_ip_count; i++) {
        if (Slave_IPs[i] == incoming_ip) {
            return false;
        }
    }
    if (slave_ip_count < MAX_SLAVES) {
        Slave_IPs[slave_ip_count++] = incoming_ip;
    } else {
        for (uint8_t i = 1; i < MAX_SLAVES; i++) {
            Slave_IPs[i - 1] = Slave_IPs[i];
        }
        Slave_IPs[MAX_SLAVES - 1] = incoming_ip;
    }
    Serial.print(">>>>>>>>>>>>>>>> ESP32 Master stored new Slave IP: ");
    Serial.println(incoming_ip.toString().c_str());
    return true;
}

void wifi_ap_mode_cb(const char *pageName, const char *parameterName, int value, int ref1, void *ref2) {
    if (value < 1 || value > 3) return;
    wifi_master_slave_forceap = (uint8_t) value; // 1=slave, 2=AP/master, 3=ForceAP
    set_wifi_mode(wifi_master_slave_forceap);
    #ifdef NVRAM
    Serial.printf("Saving Wifi Mode %d to NVRAM\r\n", wifi_master_slave_forceap);
    set_nvram_master_slave_forceap(wifi_master_slave_forceap);
    #endif
    rebuild_main_page();
}

bool wifi_handle_url(OmXmlWriter &w, OmWebRequest &request) {
    if (strcmp(request.path, "/wifi_form") != 0) {
        return false;
    }
    WebPages->renderHttpResponseHeader("text/html", 200);
    w.puts("<meta http-equiv=refresh content=\"2; URL=/\" />\n");

    if (request.query.size() < 2) {
        w.puts("Missing form parameter<BR>\n");
        return true;
    }

    const char *key = request.query[0];
    String val = String(request.query[1]);

    if (strcmp(key, "hostname") == 0) {
        #ifdef NVRAM
        val.replace("%20", "-");
        val.replace('+', '-');
        val.replace(' ', '-');
        val.replace('_', '-');
        val.replace("\"", "");
        val.replace("<", "");
        val.replace(">", "");
        val.trim();
        if (val.length() > 0) {
            Serial.printf("Received new hostname %s, saving in flash\r\n", val.c_str());
            set_hostname(val);
            restart_ota_service();
            display_iphostname();
            w.putf("Saved hostname: %s<BR>\n", get_hostname().c_str());
        } else {
            w.puts("Empty hostname ignored<BR>\n");
        }
        #else
        w.puts("NVRAM not enabled<BR>\n");
        #endif
    } else if (strcmp(key, "masterip") == 0) {
        val.replace("%20", "");
        val.replace("+", "");
        val.trim();
        IPAddress ip;
        if (ip.fromString(val) && (uint32_t)ip != 0) {
            Master_IP = ip;
            lastMasterBootToken = 0;
            slave_ip_sent = false;
            send_slave_ip_to_master_tries = 0;
            Serial.printf("Forced Master IP via web: %s\r\n", Master_IP.toString().c_str());
            send_slave_ip_to_master();
            w.putf("Forced Master IP: %s<BR>\n", Master_IP.toString().c_str());
        } else {
            w.putf("Invalid Master IP: %s<BR>\n", val.c_str());
        }
    } else if (strcmp(key, "slaveip") == 0) {
        val.replace("%20", "");
        val.replace("+", "");
        val.trim();
        IPAddress ip;
        if (ip.fromString(val) && (uint32_t)ip != 0) {
            bool added = add_slave_ip(ip);
            w.putf("%s Slave IP: %s<BR>\n", added ? "Added" : "Already known", ip.toString().c_str());
        } else {
            w.putf("Invalid Slave IP: %s<BR>\n", val.c_str());
        }
    } else if (strcmp(key, "apchannel") == 0) {
        #ifdef NVRAM
        val.trim();
        int ch = val.toInt();
        if (ch >= 1 && ch <= 14) {
            set_ap_channel((uint8_t)ch);
            ap_needs_config = true;
            w.putf("Saved AP Channel: %d<BR>\n", get_ap_channel());
        } else {
            w.putf("Invalid AP Channel (1-14): %s<BR>\n", val.c_str());
        }
        #else
        w.puts("NVRAM not enabled<BR>\n");
        #endif
    } else if (strcmp(key, "apssid") == 0) {
        #ifdef NVRAM
        val.replace("%20", " ");
        val.replace('+', ' ');
        val.replace("\"", "");
        val.replace("<", "");
        val.replace(">", "");
        val.trim();
        if (val.length() > 0) {
            set_ap_ssid(val);
            ap_needs_config = true;
            w.putf("Saved AP SSID: %s<BR>\n", get_ap_ssid().c_str());
        } else {
            w.puts("Empty AP SSID ignored<BR>\n");
        }
        #else
        w.puts("NVRAM not enabled<BR>\n");
        #endif
    } else if (strcmp(key, "beaconid") == 0) {
        #ifdef NVRAM
        val.replace("%20", "");
        val.replace("+", "");
        val.replace(" ", "");
        val.replace("\"", "");
        val.replace("<", "");
        val.replace(">", "");
        val.trim();
        if (val.length() > 0) {
            set_beacon_id(val);
            if (WIFI_SLAVE_MODE) {
                lastMasterBootToken = 0;
                slave_ip_sent = false;
            }
            w.putf("Saved Beacon ID: %s<BR>\n", get_beacon_id().c_str());
        } else {
            w.puts("Empty Beacon ID ignored<BR>\n");
        }
        #else
        w.puts("NVRAM not enabled<BR>\n");
        #endif
    } else {
        w.putf("Unknown wifi_form parameter: %s<BR>\n", key);
    }
    return true;
}

void wifi_url_handler(OmXmlWriter &w, OmWebRequest &request, int ref1, void *ref2) {
    if (wifi_handle_url(w, request)) return;
    WebPages->renderHttpResponseHeader("text/plain", 404);
    w.puts("Not Found\n");
}

void rebuild_main_page() {
    static uint8_t count=0;
    count++;

    WebPages->beginPage("Main");

    WebPages->addHtml([] (OmXmlWriter & w, int ref1, void *ref2)
    {
	// Keep track of how many times the web page is rebuilt
        w.puts(WIFI_SLAVE_MODE ? "Slave" : WIFI_FORCEAP_MODE ? "ForceAP" : "Master");
	w.puts((String(" Built: ") + __DATE__ + " " + __TIME__ ).c_str());
	w.puts(". Html Refresh: ");
	w.puts(String(count).c_str());
	w.puts("<BR>\nHostname: ");
	w.puts(get_hostname().c_str());
	w.puts("<BR>\n");
        if (WIFI_SLAVE_MODE) {
            w.puts("Master IP: ");
            w.puts("<a href=http://");
            w.puts(Master_IP.toString().c_str());
            w.puts("/>");
            w.puts(Master_IP.toString().c_str());
            w.puts("</a> ");
            w.puts("<BR>\n");
        } else {
            w.puts("Slave IPs: ");
            if (slave_ip_count == 0) {
                w.puts("None");
            } else {
                w.puts("<ul>\n");
                for(uint8_t i = 0; i < slave_ip_count; i++) {
                    w.puts("<li><a href=http://");
                    w.puts(Slave_IPs[i].toString().c_str());
                    w.puts("/>");
                    w.puts(Slave_IPs[i].toString().c_str());
                    w.puts("</a> ");
                    String hname = lookup_client_hostname(Slave_IPs[i]);
                    if (hname.length() > 0) { w.putf("(%s) ", hname.c_str()); }
                }
                w.puts("</ul>\n");
            }
            w.puts("<BR>\n");
        }
    });
    if (wifi_main_page_callback) wifi_main_page_callback();

    WebPages->beginPage("ESP");

    uint8_t ap_mode_slider = WIFI_SLAVE_MODE ? 1 : (WIFI_FORCEAP_MODE ? 3 : 2);
    WebPages->addSlider(1, 3, "AP Mode (Slave/AP/ForceAP)", wifi_ap_mode_cb, ap_mode_slider, 0);
    WebPages->addHtml([] (OmXmlWriter & w, int ref1, void *ref2)
    {
        #ifdef NVRAM
        w.putf("Hostname: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=hostname VALUE=\"%s\"><INPUT TYPE=submit VALUE=Set></FORM>", get_hostname().c_str());
        w.putf("AP Channel: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=apchannel VALUE=\"%d\"><INPUT TYPE=submit VALUE=Set></FORM>", get_ap_channel());
        w.putf("AP SSID: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=apssid VALUE=\"%s\"><INPUT TYPE=submit VALUE=Set></FORM>", get_ap_ssid().c_str());
        w.putf("Beacon ID: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=beaconid VALUE=\"%s\"><INPUT TYPE=submit VALUE=Set></FORM>", get_beacon_id().c_str());
        #endif
        if (WIFI_SLAVE_MODE) {
            w.putf("Master IP: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=masterip VALUE=\"%s\"><INPUT TYPE=submit VALUE=Set></FORM>", Master_IP.toString().c_str());
        } else {
            w.puts("Slave IP: <FORM METHOD=GET ACTION=/wifi_form><INPUT NAME=slaveip><INPUT TYPE=submit VALUE=Add></FORM>");
        }
    });
}


void listen_for_master_broadcast() {
    if (!wifi_network_stable) return;
    if (WIFI_SLAVE_MODE) {
        int packetSize;

        #ifdef WIFI_SNIFFER
            if (sniffer_caught_packet) {
                Serial.printf("\r\n[TCPDUMP] HARDWARE MAC RX: Port 4210 frame hit the antenna! (Len: %d)\r\n", sniffer_packet_len);
                sniffer_caught_packet = false;
            }
        #endif

        if (WiFi.status() == WL_CONNECTED) {
            static bool udpActive = false;
            if (!udpActive) {
                udp.begin(UDP_DISCOVERY_PORT);
                udpActive = true;
                Serial.printf(">>>>>>>>>>>>>  Slave Discovery reliably bound to port %d, listening for %s\r\n", UDP_DISCOVERY_PORT, get_beacon_id().c_str());

            }

            packetSize = udp.parsePacket();
            if (packetSize >= sizeof(MasterBeaconPacket)) {
                IPAddress senderIP = udp.remoteIP();

                MasterBeaconPacket beacon;
                udp.read((uint8_t*)&beacon, sizeof(beacon));
		beacon.beacon_id[BEACON_STR_SIZE-1]=0;
                uint32_t receivedToken = beacon.boot_token;
                
                // Reject packets that do not match our defined network ID
                String expected_beacon = get_beacon_id();
                if (strncmp(beacon.beacon_id, expected_beacon.c_str(), sizeof(beacon.beacon_id)) != 0) {
                    static bool logged_ignore_once = false;
                    static uint32_t last_ignore_log_ms = 0;
                    static uint32_t suppressed_ignore_cnt = 0;
                    uint32_t now_ms = millis();
                    if (!logged_ignore_once || (now_ms - last_ignore_log_ms) >= 300000UL) {
                        Serial.printf("!!!!!>>>>>>>>>>>>>  Slave ignoring beacon %s != %s from %s (suppressed %lu)\r\n",
                                      beacon.beacon_id, expected_beacon.c_str(), senderIP.toString().c_str(),
                                      (unsigned long)suppressed_ignore_cnt);
                        logged_ignore_once = true;
                        last_ignore_log_ms = now_ms;
                        suppressed_ignore_cnt = 0;
                    } else {
                        suppressed_ignore_cnt++;
                    }
                    return;
                }
                
                if (senderIP != Master_IP || receivedToken != lastMasterBootToken) {
                    Serial.printf(">>>>>>>>>>>>>> Master Found! IP: %s, Token: %u, ID: %s\r\n", senderIP.toString().c_str(), receivedToken, beacon.beacon_id);
                    Master_IP = senderIP;
                    rebuild_main_page();
                    lastMasterBootToken = receivedToken;
                    slave_ip_sent = false; 
                    send_slave_ip_to_master_tries = 0; 
                    
                    #ifdef WIFINOSLEEP
                      Serial.println("Now that we know master, enable WIFI Sleep to save power");
                      WiFi.setSleep(true);
                      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
                    #endif
                } else if (!slave_ip_sent) {
                    send_slave_ip_to_master_tries = 0;
                    Serial.printf(">>>>>>>>>>>>>> Need to send IP to Master %s\r\n", senderIP.toString().c_str());
                }
            }
        }
    }
}

void send_to_slaves(const char *str) {
	if (slave_ip_count > 0) {
	//#define MS_TCP_UPDATES
	#ifdef MS_TCP_UPDATES
	    uint8_t last_idx = slave_ip_count - 1;
	    WiFiClient slaveClient;
	    if (slaveClient.connect(Slave_IPs[last_idx], 23, 200)) {
		Serial.printf("Sending %s to %s via TCP\r\n", str, Slave_IPs[last_idx].toString().c_str());
		// Send the raw ASCII pattern number. The slave's Serial_Handler 
		// loop will pick it up as digits and load it into new_pattern
		slaveClient.print(str);
		slaveClient.clear();
		// Give enough time for the full data to go through before we tear down the connection
		delay(300);
		slaveClient.stop();
	    }
	#else
	    NetworkUDP udpMaster;
	    for (uint16_t tryn = 1; tryn < 3; tryn++) {
		for (uint8_t i = 0; i < slave_ip_count; i++) {
		    if (udpMaster.beginPacket(Slave_IPs[i], 23)) {
			Serial.printf("Sending %s to %s via UDP try %d\r\n", str, Slave_IPs[i].toString().c_str(), tryn);
			udpMaster.println(str); // Send the pattern digits with a newline delimiter
			udpMaster.endPacket();
			delay(5);
		    }
		}
		delay(10);
	    }
	#endif
    } else {
	Serial.printf("Wifi Master, but slave unknown, so cannot send pattern change\r\n");
    }
}

uint8_t parse_new_IP(uint64_t received_pattern) {
    uint32_t ip_part = (uint32_t)(received_pattern & 0xFFFFFFFF);
    uint8_t octet1 = (ip_part & 0xFF000000) / 0x1000000;
    uint8_t octet2 = (ip_part & 0x00FF0000) / 0x10000;
    uint8_t octet3 = (ip_part & 0x0000FF00) / 0x100;
    uint8_t octet4 = (ip_part & 0x000000FF) / 1;

    if (received_pattern >= 0x100000000ULL) {
	IPAddress incoming_ip(octet1, octet2, octet3, octet4);
	add_slave_ip(incoming_ip);
	return 1;
    } else if (received_pattern > 16777216) { // at least 4 bytes
	// If the high bit isn't set, it's the standard rPi IP
	// this is used in NFL, you could re-use this as any secondary IP
	RPI_IP = IPAddress(octet1, octet2, octet3, octet4);
	Serial.print("ESP32 received Rpi IP: ");
	Serial.println(RPI_IP.toString().c_str());
	return 1;
    }
    return 0;
}





// ###########################################################################################
// End of Network Tools, Wifi/OTA Start
// ###########################################################################################

// Prepend Master/Slave or nothing to some debug messages
void MSF_Print() {
    if (WIFI_SLAVE_MODE) Serial.print("Slave ");
    else if (WIFI_FORCEAP_MODE) Serial.print("ForceAP  ");
    else Serial.print("Master ");
}

#if 0
How do you find your device after it boots?

sauron:~# avahi-browse -rt _arduino._tcp
+  wlan0 IPv4 P1.825-64BY64                                 _arduino._tcp        local
+  wlan0 IPv4 Marc NFL-3                                    _arduino._tcp        local
+  wlan0 IPv4 P4-64BY32X2                                   _arduino._tcp        local
+  wlan0 IPv4 Marc NFL                                      _arduino._tcp        local
=  wlan0 IPv4 P1.825-64BY64                                 _arduino._tcp        local
   hostname = [P1\.825-64BY64.local]
   address = [192.168.205.187]
   port = [3232]
   txt = ["board=adafruit_matrixportal_esp32s3" "tcp_check=no" "ssh_upload=no" "auth_upload=no"]
=  wlan0 IPv4 Marc NFL-3                                    _arduino._tcp        local
   hostname = [Marc\032NFL-3.local]
   address = [192.168.205.194]
   port = [3232]
   txt = ["board=waveshare_esp32_s3_zero" "tcp_check=no" "ssh_upload=no" "auth_upload=no"]
=  wlan0 IPv4 P4-64BY32X2                                   _arduino._tcp        local
   hostname = [P4-64BY32X2.local]
   address = [192.168.205.203]
   port = [3232]
   txt = ["board=adafruit_matrixportal_esp32s3" "tcp_check=no" "ssh_upload=no" "auth_upload=no"]
=  wlan0 IPv4 Marc NFL                                      _arduino._tcp        local
   hostname = [Marc\032NFL.local]
   address = [192.168.205.218]
   port = [3232]
   txt = ["board=waveshare_esp32_s3_zero" "tcp_check=no" "ssh_upload=no" "auth_upload=no"]
#endif

// Standalone TCP listener for port 3232 on the AP interface (Used only for AP mDNS discovery)
static WiFiServer ota_tcp_listener(3232);

// merlin:~# avahi-browse -rt _arduino._tcp -d local
// +  wlan0 IPv4 Marc NFL NOFLASH Slave Oct 27 2026 21:41:48   _arduino._tcp        local
// +  wlan0 IPv4 Marc NFL NOFLASH Slave Oct 27 2026 21:41:48-3 _arduino._tcp        local
// +  wlan0 IPv4 NOFLASH-Marc-NFL-ForceAP-Oct-30-2026-12-51-48 _arduino._tcp        local
// =  wlan0 IPv4 Marc NFL NOFLASH Slave Oct 27 2026 21:41:48   _arduino._tcp        local
// hostname = [Marc\032NFL\032NOFLASH\032Slave\032Oct\03227\0322026\03221\05841\05848.local]
// address = [192.168.4.3]
// port = [3232]
// txt = ["board=waveshare_esp32_s3_zero" "tcp_check=no" "ssh_upload=no" "auth_upload=yes"]
// wlan0 IPv4 Marc NFL NOFLASH Slave Oct 27 2026 21:41:48-3 _arduino._tcp        local
// hostname = [Marc\032NFL\032NOFLASH\032Slave\032Oct\03227\0322026\03221\05841\05848-3.local]
// address = [192.168.4.4]
// port = [3232]
// txt = ["board=waveshare_esp32_s3_zero" "tcp_check=no" "ssh_upload=no" "auth_upload=yes"]
// wlan0 IPv4 NOFLASH-Marc-NFL-ForceAP-Oct-30-2026-12-51-48 _arduino._tcp        local
// hostname = [NOFLASH-Marc-NFL-ForceAP-Oct-30-2026-12-51-48.local]
// address = [192.168.4.1]
// port = [3232]
// txt = ["board=waveshare_esp32_s3_zero" "auth_upload=no"]

// Note that this does not work if the ESP32 is the AP
void restart_ota_service() {
    if (WiFi.getMode() == WIFI_MODE_NULL || WiFi.getMode() == WIFI_OFF) {
        Serial.println("[OTA] Network not ready, aborting OTA restart.");
        return;
    }

    ArduinoOTA.end();
    MDNS.end();
    ota_tcp_listener.end();
    // 1. Sanitize hostname to strict RFC alphanumeric + hyphen format
    String clean_date = String(__DATE__);
    while (clean_date.indexOf("  ") >= 0) {
        clean_date.replace("  ", " ");
    }
    clean_date.replace(" ", "-");
    String clean_time = String(__TIME__);
    clean_time.replace(":", "-");

    String ota_name = get_hostname() + "-" +
                     (WIFI_SLAVE_MODE ? "Slave-" : WIFI_FORCEAP_MODE ? "ForceAP-" : "Master-") +
                     clean_date + "-" + clean_time;

    if (ESP.getFlashChipSize() <= 5000000) {
        ota_name = "NOFLASH-" + ota_name;
    }

    // Automatically extract the board name from the Arduino core compiler flags
    #ifdef ARDUINO_VARIANT
        const char* current_board_name = ARDUINO_VARIANT;
    #else
        const char* current_board_name = "esp32_unknown";
    #endif

    // 2. Initialize MDNS explicitly before registering services
    if (!MDNS.begin(ota_name.c_str())) {
        Serial.println("[mDNS] Error setting up MDNS responder!");
    }

    // 3. Branch logic based on active interface
    if (WiFi.getMode() == WIFI_STA || WiFi.getMode() == WIFI_AP_STA) {
        // --- CLIENT MODE (SLAVE) ---
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif) {
            mdns_netif_action(sta_netif, MDNS_EVENT_ENABLE_IP4);
        }

        // ArduinoOTA handles its own mDNS cleanly on the STA interface
        ArduinoOTA.setHostname(ota_name.c_str());
        ArduinoOTA.setPassword(WIFI_OTA_PWD);
        ArduinoOTA.begin();

        // Explicitly advertise _arduino._tcp on MDNS so avahi and IDE find it immediately
        //MDNS.addService("arduino", "tcp", 3232);
        // ArduinoOTA already adds the service. Only append custom TXT records.
        MDNS.addServiceTxt("arduino", "tcp", "board", current_board_name);
        MDNS.addServiceTxt("arduino", "tcp", "auth_upload", "yes");
        Serial.printf(">>>>> [OTA] Client STA Broadcast active: %s.local:3232 <<<<<\r\n", ota_name.c_str());
    } else {
        // --- ACCESS POINT MODE (MASTER / FORCEAP) ---
        // CRITICAL ESP-IDF FIX: Force mDNS to bind to the SoftAP netif handle for IPv4.
        // Without this native IDF call, SoftAP OTA discovery fails on most devices.
        esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap_netif) {
            mdns_netif_action(ap_netif, MDNS_EVENT_ENABLE_IP4);
            Serial.println("[mDNS] Successfully attached to WIFI_AP_DEF");
        }

        // Advertise the standard Arduino OTA service
        MDNS.addService("arduino", "tcp", 3232);
        MDNS.addServiceTxt("arduino", "tcp", "board", current_board_name);
        MDNS.addServiceTxt("arduino", "tcp", "auth_upload", "no");
        Serial.printf("[mDNS] Advertising _arduino._tcp on %s.local (Board: %s)\r\n", ota_name.c_str(), current_board_name);
	// Open TCP 3232 listener directly on the AP interface to satisfy avahi-browse / nc -zv
	ota_tcp_listener.begin();
	Serial.printf(">>>>> [OTA] AP Dummy Listener & mDNS active on 192.168.4.1:3232 (%s.local) <<<<<\r\n", ota_name.c_str());
    }
}

void connectionStatus(const char *ssid, bool trying, bool failure, bool success)
{
  static uint8_t failure_cnt = 0;
  static bool ap = WIFI_FORCEAP_MODE? true: false;
  const char *what = "?";

  if (trying)       { 
      what = "trying"; 
      wifi_network_stable = false;
      set_wifi_country_jp();
      Splitter.restart(); // CRITICAL: Stop UDP poll on interface drop
  }
  else if (failure) { 
      what = "failure"; 
      failure_cnt++; 
      slave_ip_sent = false; // Reset so the slave retries if WiFi drops
      wifi_network_stable = false;
      Splitter.restart(); // CRITICAL: Stop UDP poll on interface drop
  } else if (success) { 
      what = "success"; 
      failure_cnt = 0; 
      send_slave_ip_to_master_tries = 0;
      slave_ip_sent = false;      // Forces execution update on local drop
      lastMasterBootToken = 0;    // Forces a fresh sync check via UDP stream
      wifi_network_stable = true;
      Splitter.restart();
      // Need |St for serial sync with Pi
      Serial.printf("\r\n|Started wifi, slave mode enabled? %d\r\n", WIFI_SLAVE_MODE);

      restart_ota_service();
  }
  // Disable WiFi power save to prevent LwIP from dropping broadcasts between DTIM windows 
  // May add around 200mW of power
#ifdef WIFINOSLEEP
  WiFi.setSleep(false);
  // do it both ways
  esp_wifi_set_ps(WIFI_PS_NONE);
#endif
  wifi_ps_type_t ps_type = WIFI_PS_MAX_MODEM;
  esp_wifi_get_ps(&ps_type);

  // 0 = WIFI_PS_NONE (disabled), 1 = WIFI_PS_MIN_MODEM, 2 = WIFI_PS_MAX_MODEM
  MSF_Print();
  Serial.printf("%s: connectionStatus for '%s' is now '%s' fail cnt: %d, power save: %d\r\n", __func__, ssid, what, failure_cnt, ps_type);

  if (!ap and failure_cnt > 1) {
      // For the wifi slave, allow switching forever between AP and home test network until one works
      if (WIFI_SLAVE_MODE) {
	  String ap_ssid = get_ap_ssid();
          WebServer->clearWifis();
          WiFi.disconnect();
          failure_cnt = 0;
          if (!WIFI_CLIENT_TESTING_NETWORK) {
              Serial.printf(">>>>>>>>>>>>>>>>>>>> Client/Slave mode: Too many failures with AP %s, switching to %s\r\n", ap_ssid.c_str(), WIFI_SSID);

              WebServer->addWifi(WIFI_SSID, WIFI_PASSWORD); // home test network
              WIFI_CLIENT_TESTING_NETWORK = true;
          } else {
              Serial.printf(">>>>>>>>>>>>>>>>>>>> Client/Slave mode: Too many failures with test network %s, switching to AP %s\r\n", WIFI_SSID, ap_ssid.c_str());
              WebServer->addWifi(ap_ssid, WIFI_AP_PASSWORD); // Back to AP network
              WIFI_CLIENT_TESTING_NETWORK = false;

          }
      // Switch to AP mode after 2 attempts to connect to the test network as slave
      } else { 
          String ap_ssid = get_ap_ssid();
          Serial.printf(">>>>>>>>>>>>>>>>>>>> Too many failures setting up Wifi client to %s, switching to Wifi AP mode to %s\r\n", WIFI_SSID, ap_ssid.c_str());
          ap = true;
          WebServer->clearWifis();
          WiFi.disconnect();

          // Note this forces a 4 client limit, we override in AUTO-HEAL callback
          WebServer->setAccessPoint(ap_ssid, WIFI_AP_PASSWORD);

          // Reset Splitter so it rebinds once OWS_AP_START brings up the AP interface;
          // ARDUINO_EVENT_WIFI_AP_START -> ap_needs_config will run enforce_ap_config() + restart_ota_service().
          Splitter.restart();
          failure_cnt = 0;
      }
  }
}

void set_wifi_mode(uint8_t msf) {
  if (msf == 1) {
      Serial.println(">>>>>>>>>>>>>> Configured for Wifi client (slave) mode");
      WIFI_SLAVE_MODE = true;
      WIFI_FORCEAP_MODE = false;
  }
  else if (msf == 2) {
      Serial.println(">>>>>>>>>>>>>> Configured for Wifi AP mode but will try WIFI_SSID first");
      Serial.println(">>>>>>>>>>>>>> AP/Slave may not work on some APs unless you configure proxy ARP on the AP");
      WIFI_SLAVE_MODE = false;
      WIFI_FORCEAP_MODE = false;
  }
  else if (msf == 3) {
      Serial.println(">>>>>>>>>>>>>> Configured for Wifi ForceAP");
      WIFI_SLAVE_MODE = false;
      WIFI_FORCEAP_MODE = true;
  }
  else {
      Serial.println(">>>>>>>>>>>>>> No NVRAM Config Set, will fallback to pin config or slave mode");
      WIFI_SLAVE_MODE = true;
      WIFI_FORCEAP_MODE = false;
  }
}

uint8_t get_nvram_master_slave_forceap();
// we need a callback because it calls the matrix we can't access here
static bool wifi_setup_done = false;

void wifi_setup(void (*main_page_callback)() = nullptr, void (*ota_start_callback)() = nullptr, void (*_wifi_connect_callback)() = nullptr) {
  wifi_setup_done = true;
  wifi_main_page_callback = main_page_callback;
  wifi_connect_callback = _wifi_connect_callback;
  masterBootToken = esp_random();

  Serial.println();

  // Some chips do not have NVRAM
  #if defined(NVRAM)
      Serial.println(">>>> WIFI Setup, reading bootup config from nvram..");
      wifi_master_slave_forceap = get_nvram_master_slave_forceap();
      set_wifi_mode(wifi_master_slave_forceap);
  #else
      Serial.println(">>>> Non NVRAM WIFI Setup, reading bootup config...");
  #endif

  // We can use I/O pins and wires to set default config
  // If slave mode is saved in NVRAM, allow switching to master via switch
  // if we're not forceAP, allow upgrade from master (2) to forceap (3) 
  // or upgrade from slave (1) to master or forceap.
  if (wifi_master_slave_forceap < 3) {
    #ifdef ARDUINO_WAVESHARE_ESP32_S3_ZERO
      pinMode(WAVESHARE_MASTER_PIN, INPUT_PULLDOWN);  // top left, client/slave mode
      pinMode(WAVESHARE_FORCEAP_PIN, INPUT_PULLDOWN);
      pinMode(8, OUTPUT); // used as voltage source for wiring easiness
      digitalWrite(8, HIGH);

      if (!digitalRead(WAVESHARE_MASTER_PIN) && !digitalRead(WAVESHARE_FORCEAP_PIN) && wifi_master_slave_forceap < 2) {
	  Serial.println(">>>>>>>>>>>>>> Waveshare Pin Configured for Wifi client (slave) mode");
	  WIFI_SLAVE_MODE = true;
	  WIFI_FORCEAP_MODE = false;
      } else if (digitalRead(WAVESHARE_FORCEAP_PIN)) {
	  Serial.println(">>>>>>>>>>>>>> Waveshare Pin Configured for Wifi ForceAP");
	  WIFI_SLAVE_MODE = false;
	  WIFI_FORCEAP_MODE = true;
      } else { 
	  Serial.println(">>>>>>>>>>>>>> Waveshare Pin Configured for Wifi AP mode but will try WIFI_SSID first");
	  Serial.println(">>>>>>>>>>>>>> AP/Slave may not work on some APs unless you configure proxy ARP on the AP");
	  WIFI_SLAVE_MODE = false;
	  WIFI_FORCEAP_MODE = false;
      }
    // and if nothing is done, we default as slave
    #else
      if (wifi_master_slave_forceap < 2) {
          Serial.println(">>>>>>>>>>>>>> LackOfPin Configured for Wifi client (slave) mode");
          WIFI_SLAVE_MODE = true;
      }
    #endif
  }

  Serial.println(">>>> OmWebserver Setup...");
  WebServer = new OmWebServer();
  WebServer->setStatusCallback(connectionStatus);

  WebPages = new OmWebPages();
  WebPages->setBuildDateAndTime(__DATE__, __TIME__);

  // To get the ordering we want, we start with a dummy page
  // that gets replaced with the full page later.
  WebPages->beginPage("Main");
  WebPages->addHtml([] (OmXmlWriter & w, int ref1, void *ref2)
  {
      w.putf("Placeholder\n");
  });

  WebServer->setHandler(*WebPages);
  WebPages->addUrlHandler("/wifi_form", wifi_url_handler);
  WebPages->addUrlHandler(wifi_url_handler);
  rebuild_main_page();

  // Register debug/status callbacks
  WiFi.onEvent(onApEvent);

  // Wi-Fi Event Callbacks
  WiFi.onEvent([_wifi_connect_callback](WiFiEvent_t event, WiFiEventInfo_t info) {
    Serial.printf("\n[WiFi] Connected! IP: %s | Hostname: %s.local | Telnet ready port %d (use nc, not telnet)\n",
                  WiFi.localIP().toString().c_str(),
                  get_hostname().c_str(), TELNET_PORT);

		  slave_ip_sent = false;
		  send_slave_ip_to_master_tries = 0;
		  send_slave_ip_to_master();
		  if (_wifi_connect_callback) _wifi_connect_callback();
  }, ARDUINO_EVENT_WIFI_STA_GOT_IP);

  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (WiFi.getMode() == WIFI_AP) return;
    uint8_t reason = info.wifi_sta_disconnected.reason;
    Serial.printf("\n[WiFi] Disconnected. Reason: %d\n", reason);

    // Force a reconnect if the driver gives up (e.g., AUTH_FAIL or NO_AP_FOUND)
    if (reason == 202 || reason == 201 || reason == 4) {
        if (WIFI_SLAVE_MODE && !WIFI_CLIENT_TESTING_NETWORK) {
            String ap_ssid = get_ap_ssid();
            Serial.printf("[WiFi] Forcing manual reconnect to %s...\r\n", ap_ssid.c_str());
            WiFi.begin(ap_ssid.c_str(), WIFI_AP_PASSWORD);
        } else {
            Serial.printf("[WiFi] Forcing manual reconnect... to %s\r\n", WIFI_SSID);
            WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        }
    }
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Initialize Wi-Fi driver now (STA mode avoids firing AP_START prematurely in ForceAP)
  // so JP country (ch 1-14) is active synchronously before OmWebServer's first scan/AP start.
  WiFi.mode(WIFI_STA);
  set_wifi_country_jp();

  // Are we using the fallback testing network (by default we use the AP made by the master)
  if (WIFI_SLAVE_MODE) {
      // try to connect to the ESP32 AP first
      String ap_ssid = get_ap_ssid();
      WIFI_CLIENT_TESTING_NETWORK = false;
      Serial.printf(">>>>>>>>>>>>>> Wifi slave mode, will try to connect to AP %s\r\n", ap_ssid.c_str());
      WebServer->addWifi(ap_ssid, WIFI_AP_PASSWORD); // MarcLED
  } else if (WIFI_FORCEAP_MODE) { 
    // Note this forces a 4 client limit, we override in AUTO-HEAL callback
      WebServer->setAccessPoint(get_ap_ssid(), WIFI_AP_PASSWORD);
  } else { 
      // Start as a client for home network, if that fails, connectionStatus() will take
      // the next step
      Serial.println(">>>>>>>>>>>>>> Wifi Configured for Wifi AP mode, will try to connect to " WIFI_SSID);
      WebServer->addWifi(WIFI_SSID, WIFI_PASSWORD);
  }

  // I think this is default now?
  WiFi.setAutoReconnect(true);

  ArduinoOTA.onStart([ota_start_callback]() {
    Serial.println("\r\n[OTA] Update started. Freeing network resources and locking loop.");
    ota_in_progress = true;
    
    // 1. Disable Wi-Fi sleep to prevent TCP dropped packets during flash erase CPU stalls
    WiFi.setSleep(false);
    
    // 2. Kill the Telnet server and all clients to free LwIP TCP memory buffers
    // But let's not doo that, it's nice to be able to watch the OTA being received over serial
    //Splitter.restart();

    // Execute the injected matrix code from the main file
    if (ota_start_callback) ota_start_callback();
  });

  ArduinoOTA.onError([](ota_error_t error) {
      Serial.printf("[OTA] Error[%u] - Transfer failed. Releasing loop lock.\r\n", error);
      ota_in_progress = false; 
      //WiFi.setSleep(true); // Restore default Wi-Fi power save
  });

  ArduinoOTA.onEnd([]() {
      // kill the telnet connection since we're about to reboot
      Splitter.restart();
      Serial.println("\r\n[OTA] Transfer Complete.");
      ota_in_progress = false;
  });
}

void wifi_loop() {
  ArduinoOTA.handle();
  if (ota_in_progress) return;

  Splitter.handle();
  WebServer->tick();
  if (ap_needs_config) {
      ap_needs_config = false;
      if (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA) {
          enforce_ap_config();
          restart_ota_service();
      }
  }

  listen_for_master_broadcast(); // Slave reads this continuously

  // If DHCP ever changes our IP while connected, immediately notify Master
  if (WIFI_SLAVE_MODE && wifi_network_stable && WiFi.status() == WL_CONNECTED) {
      static IPAddress lastKnownLocalIP(0, 0, 0, 0);
      IPAddress currentIP = WiFi.localIP();
      if (currentIP != lastKnownLocalIP && (uint32_t)currentIP != 0) {
          lastKnownLocalIP = currentIP;
          slave_ip_sent = false;
          send_slave_ip_to_master_tries = 0;
          send_slave_ip_to_master();
      }
  }
  
  EVERY_N_SECONDS(5) {
      broadcast_master_presence(); // Master broadcasts presence
      send_slave_ip_to_master();
  }
  
  EVERY_N_SECONDS(30) {
      if (!WIFI_SLAVE_MODE) {
  	print_ap_client_table();
      }
  }
  
  EVERY_N_SECONDS(60) {
    wifi_ps_type_t ps_type = WIFI_PS_MAX_MODEM;
    esp_wifi_get_ps(&ps_type);
    MSF_Print();
    // 8K gives Loop() - Free Stack Space: 1952
    // Debug exception reason: Stack canary watchpoint triggered (loopTask) 
    // After changing stack size to 16KB, I hae now 7916KB free
    // 0 = WIFI_PS_NONE (disabled), 1 = WIFI_PS_MIN_MODEM, 2 = WIFI_PS_MAX_MODEM
    Serial.printf("Loop() - Stack: %d, BSSID: %s, Ch: %d, RSSI: %d, PS: %d ",
        uxTaskGetStackHighWaterMark(NULL), WiFi.BSSIDstr().c_str(),
        WiFi.channel(), WiFi.RSSI(), ps_type);
      wifi_mode_t mode = WiFi.getMode();

    if (mode == WIFI_MODE_STA || mode == WIFI_MODE_APSTA) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.print("SSID: ");
        Serial.println(WiFi.SSID());
      } else {
        Serial.println("STA (Client): Disconnected");
      }
    }
    else if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) {
      Serial.print("AP SSID: ");
      Serial.println(WiFi.softAPSSID());
    }
    else if (mode == WIFI_MODE_NULL) {
      Serial.println("Wi-Fi off");
    }
    // Keep Master's LwIP ARP entry for this Slave from expiring (ARP_MAXAGE = 300s)
    if (WIFI_SLAVE_MODE && wifi_network_stable && (uint32_t)Master_IP != 0) {
        slave_ip_sent = false;
        send_slave_ip_to_master_tries = 0;
    }
    if (!WIFI_SLAVE_MODE && wifi_network_stable) {
        scan_mdns_client_hostnames();
    }
  }
}

void ota_die(const char *mesg) {
  const char *msg = mesg ? mesg : "(null)";
  Serial.printf("\r\n[FATAL] DIE: %s\r\n", msg);
  if (!wifi_setup_done) {
    Serial.println("[FATAL] Starting WiFi/OTA/Telnet for recovery...");
    wifi_setup();
  }
  uint32_t last_msg_ms = 0;
  while (1) {
    wifi_loop();
    if (!ota_in_progress && (millis() - last_msg_ms >= 5000)) {
      last_msg_ms = millis();
      Serial.printf("\r\n[FATAL] DIE (OTA/Telnet recovery active): %s\r\n", msg);
    }
    delay((uint32_t)10);
  }
}

// ####################################################################
// NVRAM Storage, please define the NVRAM Storage Name 
// ####################################################################

// From neomatrix_config.h
extern uint8_t matrix_brightness;

// from your calling code
extern void display_iphostname();

#ifdef NVRAM
  #ifndef NVRAM_BUCKET
  #error "#define NVRAM_BUCKET before including this file"
  #endif
  
  #include <Preferences.h>
  Preferences prefs;
  
  void set_hostname(const String& new_id) {
      prefs.begin(NVRAM_BUCKET, false); // Open namespace, false = read/write
      
      // Truncate to 16 chars
      String truncated = new_id.substring(0, 16);
      
      Serial.printf("%%%%%%%%%% saving hostname %s in %s\r\n", truncated.c_str(), NVRAM_BUCKET);
      // Write directly using a key. No offsets needed.
      prefs.putString("hostname", truncated);
      prefs.end();
  }
  
  String get_hostname() {
      prefs.begin(NVRAM_BUCKET, true); // true = read-only
      
      // Read the key. If it doesn't exist, return empty string
      String stored_id = prefs.getString("hostname", "");
      prefs.end();
      
      if (stored_id.length() > 0) {
          return stored_id;
      }
  
      // Fallback to eFuse MAC
      uint64_t chip_mac = ESP.getEfuseMac();
      char default_id[13];
      snprintf(default_id, sizeof(default_id), "%012llX", (unsigned long long)chip_mac);
      return String(default_id);
  }
  
  void set_nvram_brightness(const uint8_t brightness) {
      prefs.begin(NVRAM_BUCKET, false); // Open namespace, false = read/write
      
      Serial.printf("%%%%%%%%%% saving brightness %d in %s\r\n", brightness, NVRAM_BUCKET);
      prefs.putUChar("brightness", brightness);
      prefs.end();
  }
  
  uint8_t get_nvram_brightness() {
      prefs.begin(NVRAM_BUCKET, true); // true = read-only
      
      // Read the key. The second argument (64) is the default value 
      // returned if the key does not exist yet (e.g., first boot).
      uint8_t brightness = prefs.getUChar("brightness", 64);
      
      prefs.end();
      
      return brightness;
  }
  
  void set_nvram_master_slave_forceap(const uint8_t master_slave_forceap) {
      prefs.begin(NVRAM_BUCKET, false); // Open namespace, false = read/write
      
      // key length must be 15 chars or less
      Serial.printf("%%%%%%%%%% saving msforceap %d in %s\r\n", master_slave_forceap, NVRAM_BUCKET);
      prefs.putUChar("msforceap", master_slave_forceap);
      prefs.end();
  }
  
  uint8_t get_nvram_master_slave_forceap() {
      prefs.begin(NVRAM_BUCKET, true); // true = read-only
      
      // Read the key. The second argument (0) is the default value 
      // returned if the key does not exist yet (e.g., first boot).
      uint8_t master_slave_forceap = prefs.getUChar("msforceap", 0);
      
      prefs.end();
      
      return master_slave_forceap;
  }

  void set_ap_channel(uint8_t ch) {
      if (ch < 1 || ch > 14) return;
      prefs.begin(NVRAM_BUCKET, false);
      Serial.printf("%%%%%%%%%% saving apchannel %d in %s\r\n", ch, NVRAM_BUCKET);
      prefs.putUChar("apchannel", ch);
      prefs.end();
  }

  uint8_t get_ap_channel() {
      prefs.begin(NVRAM_BUCKET, true);
      uint8_t ch = prefs.getUChar("apchannel", 0);
      prefs.end();
      if (ch >= 1 && ch <= 14) return ch;
      return (uint8_t)WIFI_AP_CHANNEL;
  }

  static String cached_ap_ssid = "";
  static bool ap_ssid_loaded = false;

  void set_ap_ssid(const String& new_ssid) {
      prefs.begin(NVRAM_BUCKET, false);
      String truncated = new_ssid.substring(0, 32);
      Serial.printf("%%%%%%%%%% saving apssid %s in %s\r\n", truncated.c_str(), NVRAM_BUCKET);
      prefs.putString("apssid", truncated);
      prefs.end();
      cached_ap_ssid = (truncated.length() > 0) ? truncated : String(WIFI_AP_SSID);
      ap_ssid_loaded = true;
  }

  String get_ap_ssid() {
      if (!ap_ssid_loaded) {
          prefs.begin(NVRAM_BUCKET, true);
          String stored = prefs.getString("apssid", "");
          prefs.end();
          cached_ap_ssid = (stored.length() > 0) ? stored : String(WIFI_AP_SSID);
          ap_ssid_loaded = true;
      }
      return cached_ap_ssid;
  }

  static String cached_beacon_id = "";
  static bool beacon_id_loaded = false;

  void set_beacon_id(const String& new_id) {
      prefs.begin(NVRAM_BUCKET, false);
      String truncated = new_id.substring(0, BEACON_STR_SIZE - 1);
      Serial.printf("%%%%%%%%%% saving beaconid %s in %s\r\n", truncated.c_str(), NVRAM_BUCKET);
      prefs.putString("beaconid", truncated);
      prefs.end();
      cached_beacon_id = truncated;
      beacon_id_loaded = true;
  }

  String get_beacon_id() {
      if (!beacon_id_loaded) {
          prefs.begin(NVRAM_BUCKET, true);
          String stored = prefs.getString("beaconid", "");
          prefs.end();
          cached_beacon_id = (stored.length() > 0) ? stored : String(WIFI_BEACON_ID).substring(0, BEACON_STR_SIZE - 1);
          beacon_id_loaded = true;
      }
      return cached_beacon_id;
  }

  bool process_nvram_serial(char readchar) {
    if (readchar == 'W') {
      Serial.printf("Saving Current Brightness To Flash: %d\r\n", matrix_brightness);
      set_nvram_brightness(matrix_brightness);
    }
    else if (readchar == 'w') {
      Serial.read(); // read potential newline
      // defined and read in wifi_setup
      Serial.printf("Current Wifi Mode: %d\r\n", wifi_master_slave_forceap);
      Serial.print("Input 1 (slave), 2 (master), 3 (forceap): ");
  
      // Block efficiently until a newline arrives, building the string manually
      while (true) {
        if (Serial.available()) {
          char c = Serial.read();
	  if (c == '\n' || c == '\r' ) { break; }
          if (c < '0' || c > '3') { Serial.printf("%c invalid\r\n", c); break; }
          wifi_master_slave_forceap = c - '0';
  	  set_wifi_mode(wifi_master_slave_forceap);
          Serial.printf("Saving Wifi Mode %d to NVRAM\r\n", wifi_master_slave_forceap);
  	set_nvram_master_slave_forceap(wifi_master_slave_forceap);
        } else {
  	  wifi_loop();
  	  delay(1);
        }
      }
    }
    else if (readchar == 'i') {
      Serial.println("Serial => display IP+hostname");
      Serial.printf("Hostname %s\n", get_hostname().c_str());
      display_iphostname();
    }
    else if (readchar == 'H') {
      Serial.read(); // read potential newline
      Serial.printf("Current Hostname: %s\r\n", get_hostname().c_str());
      Serial.print("Input New Hostname: ");
  
      String newhostname = "";
      // Block efficiently until a newline arrives, building the string manually
      while (true) {
        if (Serial.available()) {
          char c = Serial.read();
          if (c == '\n') break; // End of input
          if (c == '\r') break; // End of input
  	// make hostnames compliant for networking/DNS
          if (c == ' ') c = '-';
          if (c == '_') c = '-';
          newhostname += c;
        } else {
  	// Serial can come from wifi, so allow it to run
  	wifi_loop();
  	delay(1);
        }
      }
  
      newhostname.trim(); // Clean up trailing '\r' if present
      Serial.printf("Received new hostname %s, saving in flash\r\n", newhostname.c_str());
      set_hostname(newhostname);
      Serial.println("Track hostnames in linux with: avahi-browse -rt _arduino._tcp");
      restart_ota_service();
      display_iphostname();
    }
    else {
	return 0; // couldn't process as NVRAM command
    }
    //Serial.println("NVRAM Command Done");
    return 1;
  }

  void show_nvram_func_help() {
    Serial.println("W => save brightness to NVRAM (do not save until you test it doesn't crash)");
    Serial.println("w => set wifi mode (1: slave, 2: AP, 3: ForceAP)");
    Serial.println("i => show IP + hostname");
    Serial.println("H => get and set new hostname in NVRAM");
    
  }
#endif // NVRAM

#endif // WIFI_SERIAL_OTA_H
