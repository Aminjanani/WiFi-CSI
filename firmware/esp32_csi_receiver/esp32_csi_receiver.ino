#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>

#include <esp_err.h>
#include <esp_wifi.h>
#include <ping/ping_sock.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <lwip/ip4_addr.h>

#include <strings.h>
#include <string.h>

static constexpr size_t MAX_CSI_BYTES = 384;
static constexpr size_t COMMAND_CAPACITY = 208;
static constexpr UBaseType_t CSI_QUEUE_LENGTH = 16;
static constexpr uint32_t PING_INTERVAL_MS = 15;
static constexpr uint32_t RETRY_INTERVAL_MS = 3000;

static const char *SETUP_AP_SSID = "ESP32-CSI-Setup";
static const char *SETUP_AP_PASSWORD = "SetupESP32!7391"; // Change this for your setup.

static WiFiManager wifiManager;

struct CsiFrame {
  uint32_t generation;
  uint32_t sequence;
  uint32_t timestampUs;
  int rssi;
  int noiseFloor;
  int channel;
  unsigned sigMode;
  unsigned rate;
  unsigned mcs;
  unsigned cwb;
  unsigned stbc;
  unsigned sigLen;
  unsigned length;
  unsigned firstWordInvalid;
  int8_t iq[MAX_CSI_BYTES];
};

static QueueHandle_t frameQueue = nullptr;
static portMUX_TYPE csiMux = portMUX_INITIALIZER_UNLOCKED;

static bool acceptingFrames = false;
static bool configured = false;
static bool ready = false;
static bool paused = false;
static bool csiInitialized = false;

static uint8_t sourceMac[6] = {};
static uint32_t generation = 0;
static uint32_t sequenceNumber = 0;
static uint32_t droppedFrames = 0;
static uint32_t invalidLengthFrames = 0;

static esp_ping_handle_t pingHandle = nullptr;
static uint32_t lastRetryMs = 0;

static void configModeCallback(WiFiManager *manager) {
  Serial.println("Wi-Fi configuration portal is active.");
  Serial.print("Connect to setup AP: ");
  Serial.println(manager->getConfigPortalSSID());
  Serial.print("Portal IP: ");
  Serial.println(WiFi.softAPIP());
}

// Runs in the Wi-Fi task. Serial output is done in loop(), outside the callback.
static void csiReceiveCallback(void *, wifi_csi_info_t *info) {
  if (info == nullptr || info->buf == nullptr) {
    return;
  }

  CsiFrame frame = {};

  portENTER_CRITICAL(&csiMux);
  bool keep = acceptingFrames &&
              memcmp(info->mac, sourceMac, sizeof(sourceMac)) == 0;

  if (keep &&
      (info->len == 0 || info->len > MAX_CSI_BYTES || (info->len & 1))) {
    ++invalidLengthFrames;
    keep = false;
  }

  if (keep) {
    frame.generation = generation;
    frame.sequence = ++sequenceNumber;
  }
  portEXIT_CRITICAL(&csiMux);

  if (!keep) {
    return;
  }

  frame.timestampUs = info->rx_ctrl.timestamp;
  frame.rssi = info->rx_ctrl.rssi;
  frame.noiseFloor = info->rx_ctrl.noise_floor;
  frame.channel = info->rx_ctrl.channel;
  frame.sigMode = info->rx_ctrl.sig_mode;
  frame.rate = info->rx_ctrl.rate;
  frame.mcs = info->rx_ctrl.mcs;
  frame.cwb = info->rx_ctrl.cwb;
  frame.stbc = info->rx_ctrl.stbc;
  frame.sigLen = info->rx_ctrl.sig_len;
  frame.firstWordInvalid = info->first_word_invalid ? 1U : 0U;
  frame.length = info->len;
  memcpy(frame.iq, info->buf, frame.length);

  if (xQueueSend(frameQueue, &frame, 0) != pdTRUE) {
    portENTER_CRITICAL(&csiMux);
    ++droppedFrames;
    portEXIT_CRITICAL(&csiMux);
  }
}

static void updateCaptureGate() {
  portENTER_CRITICAL(&csiMux);
  acceptingFrames = ready && !paused;
  ++generation;
  portEXIT_CRITICAL(&csiMux);

  if (frameQueue != nullptr) {
    xQueueReset(frameQueue);
  }
}

static bool initializeCsi() {
  esp_err_t err = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  if (err != ESP_OK) {
    Serial.printf("CSI ERROR set bandwidth: %s\n", esp_err_to_name(err));
    return false;
  }

  err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (err != ESP_OK) {
    Serial.printf("CSI WARNING set power save: %s\n", esp_err_to_name(err));
  }

  wifi_csi_config_t config = {};
  config.lltf_en = true;
  config.htltf_en = false;
  config.stbc_htltf2_en = false;
  config.ltf_merge_en = true;
  config.channel_filter_en = true;
  config.manu_scale = true;
  config.shift = 1;

  err = esp_wifi_set_csi_config(&config);
  if (err != ESP_OK) {
    Serial.printf("CSI ERROR set config: %s\n", esp_err_to_name(err));
    return false;
  }

  err = esp_wifi_set_csi_rx_cb(csiReceiveCallback, nullptr);
  if (err != ESP_OK) {
    Serial.printf("CSI ERROR register callback: %s\n", esp_err_to_name(err));
    return false;
  }

  err = esp_wifi_set_csi(true);
  if (err != ESP_OK) {
    Serial.printf("CSI ERROR enable capture: %s\n", esp_err_to_name(err));
    return false;
  }

  Serial.println("CSI receiver enabled.");
  return true;
}

static void stopPing() {
  if (pingHandle != nullptr) {
    esp_ping_stop(pingHandle);
    esp_ping_delete_session(pingHandle);
    pingHandle = nullptr;
  }
}

static void stopLink() {
  ready = false;
  updateCaptureGate();
  stopPing();
}

static bool startLink() {
  wifi_ap_record_t ap = {};
  esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
  if (err != ESP_OK) {
    Serial.printf("CSI ERROR read AP: %s\n", esp_err_to_name(err));
    return false;
  }

  const IPAddress gateway = WiFi.gatewayIP();
  if (gateway == IPAddress(0, 0, 0, 0)) {
    Serial.println("CSI ERROR no gateway address.");
    return false;
  }

  ip4_addr_t gatewayAddress;
  IP4_ADDR(&gatewayAddress, gateway[0], gateway[1], gateway[2], gateway[3]);

  esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
  config.target_addr.u_addr.ip4.addr = gatewayAddress.addr;
  config.target_addr.type = ESP_IPADDR_TYPE_V4;
  config.count = ESP_PING_COUNT_INFINITE;
  config.interval_ms = PING_INTERVAL_MS;
  config.timeout_ms = 50;
  config.data_size = 1;

  esp_ping_callbacks_t callbacks = {};
  err = esp_ping_new_session(&config, &callbacks, &pingHandle);
  if (err != ESP_OK) {
    pingHandle = nullptr;
    Serial.printf("CSI ERROR create ping: %s\n", esp_err_to_name(err));
    return false;
  }

  err = esp_ping_start(pingHandle);
  if (err != ESP_OK) {
    stopPing();
    Serial.printf("CSI ERROR start ping: %s\n", esp_err_to_name(err));
    return false;
  }

  portENTER_CRITICAL(&csiMux);
  memcpy(sourceMac, ap.bssid, sizeof(sourceMac));
  portEXIT_CRITICAL(&csiMux);

  Serial.printf("Connected AP BSSID: %02x:%02x:%02x:%02x:%02x:%02x channel %u\n",
                ap.bssid[0], ap.bssid[1], ap.bssid[2],
                ap.bssid[3], ap.bssid[4], ap.bssid[5], ap.primary);

  ready = true;
  updateCaptureGate();
  return true;
}

static void printFrame(const CsiFrame &frame) {
  static char line[128 + 5 * MAX_CSI_BYTES];

  int written = snprintf(
      line, sizeof(line),
      "CSI,%lu,%lu,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,\"",
      static_cast<unsigned long>(frame.sequence),
      static_cast<unsigned long>(frame.timestampUs),
      frame.rssi, frame.noiseFloor, frame.channel,
      frame.sigMode, frame.rate, frame.mcs, frame.cwb, frame.stbc,
      frame.sigLen, frame.length, frame.firstWordInvalid);

  if (written < 0 || static_cast<size_t>(written) >= sizeof(line)) {
    return;
  }

  size_t used = static_cast<size_t>(written);

  for (unsigned i = 0; i < frame.length; ++i) {
    int n = snprintf(line + used, sizeof(line) - used, "%d%c",
                     static_cast<int>(frame.iq[i]),
                     (i + 1 == frame.length) ? '"' : ';');
    if (n < 0 || static_cast<size_t>(n) >= sizeof(line) - used) {
      return;
    }
    used += static_cast<size_t>(n);
  }

  Serial.println(line);
}

static int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool decodeHex(const char *hex, uint8_t *out, size_t capacity,
                      size_t &decodedLength) {
  const size_t chars = strlen(hex);
  if ((chars & 1U) != 0 || chars / 2 > capacity) {
    return false;
  }

  decodedLength = chars / 2;
  for (size_t i = 0; i < decodedLength; ++i) {
    const int high = hexDigit(hex[2 * i]);
    const int low = hexDigit(hex[2 * i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }

    out[i] = static_cast<uint8_t>((high << 4) | low);
    if (out[i] == 0) {
      return false;
    }
  }

  return true;
}

// Used by configure_wifi.py: JOIN <SSID hex> <password hex>
static void joinNetwork(char *arguments) {
  char *passwordHex = strchr(arguments, ' ');
  if (passwordHex == nullptr) {
    Serial.println("WIFI ERROR invalid arguments");
    return;
  }

  *passwordHex++ = '\0';

  uint8_t ssid[32] = {};
  uint8_t password[64] = {};
  size_t ssidLength = 0;
  size_t passwordLength = 0;

  if (!decodeHex(arguments, ssid, sizeof(ssid), ssidLength) ||
      !decodeHex(passwordHex, password, sizeof(password), passwordLength) ||
      ssidLength == 0) {
    Serial.println("WIFI ERROR invalid credentials format");
    return;
  }

  char ssidText[33] = {};
  char passwordText[65] = {};
  memcpy(ssidText, ssid, ssidLength);
  memcpy(passwordText, password, passwordLength);

  stopLink();
  configured = true;

  WiFi.persistent(true);
  WiFi.disconnect(false, false);
  delay(100);

  WiFi.begin(ssidText, passwordText);
  Serial.println("WIFI SAVED");
}

static void printScanSsid(const uint8_t *ssid) {
  bool any = false;

  for (size_t i = 0; i < 32 && ssid[i] != 0; ++i) {
    const unsigned c = ssid[i];
    if (c >= 32 && c <= 126 && c != '\\') {
      Serial.write(static_cast<uint8_t>(c));
    } else {
      Serial.printf("\\x%02x", c);
    }
    any = true;
  }

  if (!any) {
    Serial.print("<hidden>");
  }
}

static void scanNetworks() {
  const bool wasPaused = paused;
  paused = true;
  updateCaptureGate();

  Serial.println("SCAN BEGIN");

  wifi_scan_config_t config = {};
  config.scan_type = WIFI_SCAN_TYPE_PASSIVE;
  config.show_hidden = true;

  esp_err_t err = esp_wifi_scan_start(&config, true);
  uint16_t count = 0;

  if (err == ESP_OK) {
    err = esp_wifi_scan_get_ap_num(&count);

    for (uint16_t i = 0; err == ESP_OK && i < count; ++i) {
      wifi_ap_record_t ap = {};
      err = esp_wifi_scan_get_ap_record(&ap);
      if (err != ESP_OK) break;

      const int isSource =
          ready && memcmp(ap.bssid, sourceMac, sizeof(sourceMac)) == 0;

      Serial.printf("AP %02x:%02x:%02x:%02x:%02x:%02x channel=%u rssi=%d source=%d ssid=",
                    ap.bssid[0], ap.bssid[1], ap.bssid[2],
                    ap.bssid[3], ap.bssid[4], ap.bssid[5],
                    ap.primary, ap.rssi, isSource);
      printScanSsid(ap.ssid);
      Serial.println();
    }

    if (err != ESP_OK) {
      esp_wifi_clear_ap_list();
    }
  }

  Serial.printf("SCAN END %s count=%u\n", esp_err_to_name(err), count);

  paused = wasPaused;
  updateCaptureGate();
}

static void printStatus() {
  uint32_t frames;
  uint32_t dropped;
  uint32_t invalid;

  portENTER_CRITICAL(&csiMux);
  frames = sequenceNumber;
  dropped = droppedFrames;
  invalid = invalidLengthFrames;
  portEXIT_CRITICAL(&csiMux);

  const char *wifiState =
      ready ? "ready" : (configured ? "connecting" : "unconfigured");
  const char *captureState =
      paused ? "stopped" : (ready ? "running" : "waiting");

  Serial.printf("IDF-CSI STATUS wifi=%s capture=%s frames=%lu dropped=%lu invalid_length=%lu\n",
                wifiState, captureState,
                static_cast<unsigned long>(frames),
                static_cast<unsigned long>(dropped),
                static_cast<unsigned long>(invalid));
}

static void openConfigPortal() {
  stopLink();

  Serial.println("Opening Wi-Fi configuration portal.");
  const bool connected =
      wifiManager.startConfigPortal(SETUP_AP_SSID, SETUP_AP_PASSWORD);

  if (connected) {
    configured = true;
    Serial.println("Wi-Fi connected through the configuration portal.");
  } else {
    Serial.println("Configuration portal ended without connecting.");
  }
}

static void handleCommand(char *line) {
  if (strcasecmp(line, "STATUS") == 0) {
    printStatus();
  } else if (strcasecmp(line, "STOP") == 0) {
    paused = true;
    updateCaptureGate();
    Serial.println("CSI capture STOPPED.");
  } else if (strcasecmp(line, "START") == 0) {
    paused = false;
    updateCaptureGate();
    Serial.println("CSI capture STARTED.");
  } else if (strcasecmp(line, "SCAN") == 0) {
    scanNetworks();
  } else if (strcasecmp(line, "PORTAL") == 0) {
    openConfigPortal();
  } else if (strncmp(line, "JOIN ", 5) == 0) {
    joinNetwork(line + 5);
  } else if (*line != '\0') {
    Serial.println("Unknown command. Use START, STOP, STATUS, SCAN or PORTAL.");
  }
}

static void readCommands() {
  static char line[COMMAND_CAPACITY];
  static size_t used = 0;
  static bool overflow = false;

  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r') continue;

    if (c == '\n') {
      line[used] = '\0';
      if (!overflow) {
        handleCommand(line);
      } else {
        Serial.println("Command too long.");
      }

      memset(line, 0, sizeof(line));
      used = 0;
      overflow = false;
    } else if (used < sizeof(line) - 1) {
      line[used++] = c;
    } else {
      overflow = true;
    }
  }
}

void setup() {
  Serial.begin(921600);
  delay(500);

  Serial.println();
  Serial.println("ESP32 Router-based CSI receiver (Arduino).");
  Serial.println("Commands: STATUS, START, STOP, SCAN, PORTAL, JOIN");

  frameQueue = xQueueCreate(CSI_QUEUE_LENGTH, sizeof(CsiFrame));
  if (frameQueue == nullptr) {
    Serial.println("ERROR: could not create CSI queue.");
    while (true) delay(1000);
  }

  WiFi.persistent(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  wifiManager.setAPCallback(configModeCallback);
  wifiManager.setConnectTimeout(20);
  wifiManager.setConfigPortalTimeout(180);

  // Connect using saved credentials, or open the captive portal for setup.
  const bool connected =
      wifiManager.autoConnect(SETUP_AP_SSID, SETUP_AP_PASSWORD);

  configured = connected;
  if (!connected) {
    Serial.println("Wi-Fi setup timed out or failed. Send PORTAL to try again.");
  }

  csiInitialized = initializeCsi();

  wifi_config_t saved = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &saved) == ESP_OK &&
      saved.sta.ssid[0] != 0) {
    configured = true;
  }

  Serial.println("CSI CSV fields: CSI,seq,us,rssi,noise,channel,sig_mode,rate,mcs,cwb,stbc,sig_len,len,first_word_invalid,\"iq\"");
}

void loop() {
  readCommands();

  const uint32_t now = millis();
  const bool connected = WiFi.status() == WL_CONNECTED;

  if (!connected && ready) {
    stopLink();
    Serial.println("Wi-Fi lost. CSI/ping session paused.");
    lastRetryMs = now;
  }

  if (connected && !ready && csiInitialized &&
      now - lastRetryMs >= RETRY_INTERVAL_MS) {
    lastRetryMs = now;
    if (!startLink()) {
      stopLink();
    }
  }

  if (!connected && configured &&
      now - lastRetryMs >= RETRY_INTERVAL_MS) {
    lastRetryMs = now;
    esp_wifi_connect();
  }

  CsiFrame frame;
  while (xQueueReceive(frameQueue, &frame, 0) == pdTRUE) {
    bool current;
    portENTER_CRITICAL(&csiMux);
    current = ready && !paused && frame.generation == generation;
    portEXIT_CRITICAL(&csiMux);

    if (current) {
      printFrame(frame);
    }
  }

  static uint32_t lastReportedDrops = 0;
  static uint32_t lastReportedInvalid = 0;

  uint32_t dropsNow;
  uint32_t invalidNow;

  portENTER_CRITICAL(&csiMux);
  dropsNow = droppedFrames;
  invalidNow = invalidLengthFrames;
  portEXIT_CRITICAL(&csiMux);

  if (dropsNow != lastReportedDrops) {
    Serial.printf("Warning: CSI queue dropped %lu frame(s).\n",
                  static_cast<unsigned long>(dropsNow - lastReportedDrops));
    lastReportedDrops = dropsNow;
  }

  if (invalidNow != lastReportedInvalid) {
    Serial.printf("Warning: ignored %lu invalid-length CSI frame(s).\n",
                  static_cast<unsigned long>(invalidNow - lastReportedInvalid));
    lastReportedInvalid = invalidNow;
  }

  delay(1);
}