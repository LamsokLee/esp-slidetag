// esp-slidetag: ESP32 bridge for the Kodak SlideTag.
// Serves a web portal over Wi-Fi (upload a photo -> browser converts it to an
// XTEK slide -> ESP32 pushes it to the tag over BLE with the NimBLE transport
// the tag requires: big MTU, 180-byte chunks, gentle pacing).
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include "xtek.h"
#include "portal.h"

// Wi-Fi credentials are NOT compiled in. They are entered once on the
// first-boot setup page and stored in the ESP32's NVS flash (Preferences).
// Optional code fallback for headless installs:
#define WIFI_SSID ""
#define WIFI_PASS ""
#define AP_SSID "esp-slidetag"
// Fallback clock if NTP is unavailable (Unix time at build; date +%s)
static const uint32_t BUILD_EPOCH = 0; // <-- set me if you never use Wi-Fi STA

static const char* TARGET_NAME = "MS01-Find My";
static int PAGE = 1211;  // mutable: /pagesize?bytes=N experiments with bigger page frames
static const size_t MAX_SLIDE = 49152;

static WebServer server(80);
static DNSServer dnsServer;
static Preferences prefs;
static bool apMode = false;
static String staSsid = "";

// In-memory log ring (last ~6 KB) mirrored to the portal at /log.
static String logBuf;
static void logf(const char* fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  Serial.print(line);
  logBuf += line;
  if (logBuf.length() > 6144) logBuf = logBuf.substring(logBuf.length() - 6144);
}
static uint8_t pendingBuf[MAX_SLIDE];
static size_t pendingLen = 0;
static bool hasPending = false;
static bool wantSend = false;
static bool g_sending = false;
static String lastStatus = "boot";

// Wait while still answering web requests. The send path blocks the main
// loop for the whole transfer, so without this the portal's /log and
// /status polls hang until the send is over and the log appears frozen.
static void pumpDelay(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) { server.handleClient(); delay(2); }
}

static uint32_t currentEpoch() {
  time_t now = time(nullptr);
  if (now > 1700000000) return (uint32_t)now;
  return BUILD_EPOCH;
}

// ---------------- BLE send (the recipe that works) ----------------
static NimBLEAdvertisedDevice* g_target = nullptr;
static NimBLERemoteCharacteristic* g_writeChr = nullptr;
static volatile bool g_replyReady = false;
static uint8_t g_replyBuf[512];
static size_t g_replyLen = 0;

class ScanCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* dev) override {
    if (dev->haveName() && dev->getName() == TARGET_NAME) {
      g_target = dev;
      NimBLEDevice::getScan()->stop();
      logf("FOUND %s rssi %d\n", dev->getAddress().toString().c_str(), dev->getRSSI());
    }
  }
};

static void notifyCb(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool isNotify) {
  if (len <= sizeof(g_replyBuf)) {
    memcpy(g_replyBuf, data, len);
    g_replyLen = len;
    g_replyReady = true;
  }
}

static void putU32(uint8_t* p, uint32_t n) {
  p[0] = (n >> 24) & 255; p[1] = (n >> 16) & 255; p[2] = (n >> 8) & 255; p[3] = n & 255;
}

static size_t buildCmd(uint8_t* out, uint8_t cmd, const uint8_t* params, size_t plen) {
  out[0] = 'X'; out[1] = 'T'; out[2] = 'E'; out[3] = 0x01;
  out[4] = (uint8_t)(6 + 1 + plen);
  uint8_t sum = cmd;
  for (size_t i = 0; i < plen; i++) sum += params[i];
  out[5] = sum;
  out[6] = cmd;
  memcpy(out + 7, params, plen);
  return 7 + plen;
}

static int g_chunk = 180;
static int g_writeFails = 0;
static bool g_skipWipe = false;
static void writeStream(const uint8_t* data, size_t len) {
  size_t i = 0;
  while (i < len) {
    size_t n = len - i;
    if (n > (size_t)g_chunk) n = g_chunk;
    if (!g_writeChr->writeValue(data + i, n, false)) {
      if (g_writeFails < 5) logf("WRITE FAIL at stream offset %d\n", (int)i);
      g_writeFails++;
    }
    i += n;
    pumpDelay(150);
  }
}

struct Reply { bool got; uint8_t cmd; bool ok; uint8_t status; uint8_t bitmap[64]; size_t bitmapLen; };

static Reply ask(const char* label, const uint8_t* frame, size_t len, uint32_t timeoutMs = 12000) {
  Reply r; r.got = false; r.cmd = 0; r.ok = false; r.status = 0; r.bitmapLen = 0;
  g_replyReady = false; g_replyLen = 0;
  writeStream(frame, len);
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (g_replyReady && g_replyLen >= 8 && g_replyBuf[0] == 'X' && g_replyBuf[1] == 'T' && g_replyBuf[2] == 'E' && g_replyBuf[3] == 0x04) {
      r.got = true; r.cmd = g_replyBuf[6]; r.status = g_replyBuf[7]; r.ok = (g_replyBuf[7] == 0xFF);
      if (g_replyLen > 8) { r.bitmapLen = min((size_t)64, g_replyLen - 8); memcpy(r.bitmap, g_replyBuf + 8, r.bitmapLen); }
      logf("ASK %s cmd %u ok %d status %u\n", label, r.cmd, r.ok, r.status);
      return r;
    }
    pumpDelay(10);
  }
  logf("ASK %s NO REPLY\n", label);
  return r;
}

static bool sendSlide(const uint8_t* payload, size_t payloadLen) {
  g_target = nullptr;
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(97);
  scan->setWindow(37);
  logf("SCAN up to 60s - press the tag button\n");
  lastStatus = "scanning for tag - press its button";
  for (int attempt = 0; attempt < 10 && !g_target; attempt++) {
    if (attempt) { logf("SCAN RETRY round %d of 10\n", attempt + 1); pumpDelay(50); }
    scan->start(6, false);
  }
  if (!g_target) { lastStatus = "tag not found (press its button and retry)"; return false; }
  lastStatus = "tag found (" + String(g_target->getRSSI()) + " dBm) - connecting";

  NimBLEClient* client = NimBLEDevice::createClient();
  client->setConnectTimeout(20);
  if (!client->connect(g_target)) {
    lastStatus = "connect failed - retrying once";
    logf("CONNECT FAILED - retrying once\n");
    NimBLEDevice::deleteClient(client);
    pumpDelay(1000);
    client = NimBLEDevice::createClient();
    client->setConnectTimeout(20);
    if (!client->connect(g_target)) { lastStatus = "connect failed (tag too far from the ESP32?)"; NimBLEDevice::deleteClient(client); return false; }
  }
  logf("CONNECTED mtu %u\n", client->getMTU());
  lastStatus = "connected (MTU " + String(client->getMTU()) + ") - sending";

  NimBLERemoteService* svc = client->getService(NimBLEUUID("00002760-08c2-11e1-9073-0e8ac72e1001"));
  NimBLERemoteCharacteristic* notifyChr = nullptr;
  if (svc) {
    g_writeChr = svc->getCharacteristic(NimBLEUUID("00002760-08c2-11e1-9073-0e8ac72e0001"));
    notifyChr = svc->getCharacteristic(NimBLEUUID("00002760-08c2-11e1-9073-0e8ac72e0002"));
  }
  if (!svc || !g_writeChr || !notifyChr) {
    lastStatus = "transfer service not found";
    client->disconnect(); NimBLEDevice::deleteClient(client);
    return false;
  }
  if (notifyChr->canNotify()) notifyChr->registerForNotify(notifyCb);
  pumpDelay(300);

  int mtu = client->getMTU();
  g_chunk = mtu > 3 ? min(180, mtu - 3) : 20;
  lastStatus = "sending image to tag";
  uint32_t epoch = currentEpoch();
  logf("CHUNK %d MTU %d EPOCH %u PAYLOAD %u\n", g_chunk, mtu, epoch, (unsigned)payloadLen);

  uint8_t frame[64];
  uint8_t params[16];
  size_t flen;
  putU32(params, epoch);
  flen = buildCmd(frame, 0x07, params, 4);
  ask("Clock", frame, flen);
  params[0] = 0;
  flen = buildCmd(frame, 0x1C, params, 1);
  ask("PlayInOrder", frame, flen);
  if (!g_skipWipe) {
    params[0] = 3; params[1] = 5; params[2] = 0; params[3] = 0;
    putU32(params + 4, epoch);
    memset(params + 8, 0, 4);
    flen = buildCmd(frame, 0x1B, params, 12);
    ask("Wipe", frame, flen);
  } else {
    logf("WIPE SKIPPED (overwrite in place)\n");
  }
  putU32(params, payloadLen);
  flen = buildCmd(frame, 0x01, params, 4);
  ask("ClearSpace", frame, flen);

  int totalPages = (payloadLen + PAGE - 1) / PAGE;
  static uint8_t page[9 + 8192];
  int todoList[32];
  int todoCount = totalPages;
  for (int i = 0; i < totalPages; i++) todoList[i] = i;
  Reply saveReply; saveReply.got = false; saveReply.ok = false;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (attempt) logf("RESEND round %d: %d page(s) missing\n", attempt, todoCount);
    for (int t = 0; t < todoCount; t++) {
      int idx = todoList[t];
      size_t chunkLen = payloadLen - (size_t)idx * PAGE;
      if (chunkLen > PAGE) chunkLen = PAGE;
      size_t plen2 = 9 + chunkLen;
      page[0] = 'X'; page[1] = 'T'; page[2] = 'E'; page[3] = 0x02;
      page[4] = (plen2 >> 8) & 255; page[5] = plen2 & 255;
      page[7] = totalPages; page[8] = idx;
      memcpy(page + 9, payload + (size_t)idx * PAGE, chunkLen);
      uint16_t s = 0;
      for (size_t i = 7; i < plen2; i++) s += page[i];
      page[6] = s & 255;
      g_replyReady = false;
      writeStream(page, plen2);
      pumpDelay(1500);
      if (g_replyReady) {
        char hx[80];
        int n = g_replyLen < 24 ? (int)g_replyLen : 24;
        int o = 0;
        for (int i = 0; i < n; i++) o += snprintf(hx + o, sizeof(hx) - o, "%02x", g_replyBuf[i]);
        logf("MID NOTIFY after page %d len %d: %s\n", idx, (int)g_replyLen, hx);
        g_replyReady = false;
      }
    }
    params[0] = 3; params[1] = 1; params[2] = 1; params[3] = 1;
    putU32(params + 4, epoch);
    memset(params + 8, 0, 4);
    flen = buildCmd(frame, 0x1B, params, 12);
    pumpDelay(3000);
    if (g_replyReady) { logf("PRE-SAVE pending notify len %d status %d", (int)g_replyLen, g_replyLen > 7 ? g_replyBuf[7] : -1); g_replyReady = false; }
    saveReply = ask("SaveSlot1", frame, flen, 20000);
    logf("SAVE reply len %d", (int)g_replyLen);
    for (int sretry = 0; sretry < 3 && saveReply.got && !saveReply.ok && saveReply.bitmapLen == 0; sretry++) {
      logf("SAVE RETRY %d after status %u\n", sretry + 1, saveReply.status);
      pumpDelay(1500);
      saveReply = ask("SaveSlot1", frame, flen, 20000);
    }
    todoCount = 0;
    if (saveReply.got && !saveReply.ok && saveReply.bitmapLen > 0) {
      for (int i = 0; i < totalPages; i++) {
        size_t bi = i >> 3;
        uint8_t byte = bi < saveReply.bitmapLen ? saveReply.bitmap[bi] : 0;
        if (!((byte >> (7 - (i & 7))) & 1)) todoList[todoCount++] = i;
      }
    }
    if (!todoCount) break;
  }

  bool ok = saveReply.got && saveReply.ok;
  logf("WRITE FAILS total %d\n", g_writeFails);
  lastStatus = ok ? "SENT OK - tag should redraw in ~30s" : "save failed (see serial log)";
  pumpDelay(1000);
  client->disconnect();
  NimBLEDevice::deleteClient(client);
  g_writeChr = nullptr;
  return ok;
}

// ---------------- Portal ----------------
static String setupPage(const String& note) {
  String h = "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
             "<title>esp-slidetag setup</title><style>"
             "body{font-family:system-ui,sans-serif;margin:16px;max-width:480px}"
             "input,select{width:100%;padding:9px;margin:6px 0;font-size:16px}"
             "button{padding:10px 16px;font-size:16px}</style></head><body>"
             "<h1>esp-slidetag Wi-Fi setup</h1>";
  if (note.length()) h += "<p>" + note + "</p>";
  h += "<form method=\"POST\" action=\"/setup\"><label>Network</label><select name=\"ssid\">";
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length()) h += "<option value=\"" + s + "\">" + s + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  h += "</select><label>Password</label>"
       "<input type=\"password\" name=\"pass\" autocomplete=\"current-password\">"
       "<button type=\"submit\">Save and connect</button></form>"
       "<p>Credentials are stored only on this ESP32 (NVS flash). "
       "Hold the BOOT button for 5 s at power-up to forget them.</p></body></html>";
  return h;
}

static void handleSetupPage() {
  server.send(200, "text/html", setupPage(""));
}

static void handleSetupSave() {
  if (!server.hasArg("ssid") || !server.arg("ssid").length()) {
    server.send(400, "text/html", setupPage("Pick a network first."));
    return;
  }
  prefs.begin("esp-slidetag", false);
  prefs.putString("ssid", server.arg("ssid"));
  prefs.putString("pass", server.arg("pass"));
  prefs.end();
  server.send(200, "text/html",
              "<!doctype html><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
              "<body style=\"font-family:system-ui,sans-serif;margin:16px\">"
              "<h1>Saved</h1><p>Rebooting and joining your Wi-Fi. Then open "
              "<b>http://esp-slidetag.local</b> on that network.</p></body>");
  delay(800);
  ESP.restart();
}

static void handleForget() {
  prefs.begin("esp-slidetag", false);
  prefs.clear();
  prefs.end();
  server.send(200, "text/plain", "Wi-Fi forgotten - rebooting into setup mode");
  delay(800);
  ESP.restart();
}

static void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  if (apMode) { handleSetupPage(); return; }
  server.send_P(200, "text/html", PORTAL_HTML);
}

static bool g_uploadIgnored = false;
static void handleUploadData() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    // An upload arriving mid-send (the send path pumps web requests while
    // it waits) must not overwrite the image being transferred.
    g_uploadIgnored = g_sending;
    if (g_uploadIgnored) { logf("UPLOAD IGNORED - send in progress\n"); return; }
    pendingLen = 0;
    logf("UPLOAD START %u bytes expected\n", (unsigned)up.totalSize);
  } else if (g_uploadIgnored) {
    if (up.status == UPLOAD_FILE_END) g_uploadIgnored = false;
    return;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    size_t before = pendingLen;
    if (pendingLen + up.currentSize <= MAX_SLIDE) {
      memcpy(pendingBuf + pendingLen, up.buf, up.currentSize);
      pendingLen += up.currentSize;
    }
    if (before / 4096 != pendingLen / 4096) logf("UPLOAD ... %u bytes so far\n", (unsigned)pendingLen);
  } else if (up.status == UPLOAD_FILE_END) {
    hasPending = pendingLen >= 4096;
    lastStatus = hasPending ? ("image uploaded: " + String(pendingLen) + " bytes, ready to send") : "upload too small";
    logf("UPLOAD END %u bytes\n", (unsigned)pendingLen);
  }
}

static void handleUpload() {
  if (!hasPending) logf("UPLOAD FAILED - no file data received (stale page? reload the portal)\n");
  server.send(200, "text/plain", hasPending ? ("stored " + String(pendingLen) + " bytes") : "upload failed");
}

static void handleSend() {
  if (g_sending) { server.send(409, "text/plain", "send already in progress"); return; }
  if (!hasPending) { server.send(400, "text/plain", "no image uploaded yet"); return; }
  g_skipWipe = server.hasArg("nowipe");
  wantSend = true;
  server.send(200, "text/plain", "queued - press the tag button now");
}

static void handleTest() {
  if (g_sending) { server.send(409, "text/plain", "send already in progress"); return; }
  memcpy(pendingBuf, XTEK, XTEK_LEN);
  pendingLen = XTEK_LEN;
  hasPending = true;
  wantSend = true;
  server.send(200, "text/plain", "test pattern queued - press the tag button now");
}

static void handleStatus() {
  String s = "mode: ";
  s += apMode ? ("setup access point " + String(AP_SSID) + ", ip " + WiFi.softAPIP().toString())
              : ("Wi-Fi client on " + staSsid + ", ip " + WiFi.localIP().toString());
  s += "\nimage: ";
  s += hasPending ? (String(pendingLen) + " bytes ready") : "none uploaded";
  s += "\nlast: " + lastStatus;
  server.send(200, "text/plain", s);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("ESP-SLIDETAG START");

  NimBLEDevice::init("");
  NimBLEDevice::setMTU(512);
  static ScanCallbacks scanCb;
  NimBLEDevice::getScan()->setAdvertisedDeviceCallbacks(&scanCb);

  // BOOT button (GPIO0) held at power-up forgets stored Wi-Fi credentials.
  pinMode(0, INPUT_PULLUP);
  if (digitalRead(0) == LOW) {
    uint32_t t0 = millis();
    while (digitalRead(0) == LOW && millis() - t0 < 5000) delay(50);
    if (millis() - t0 >= 5000) {
      prefs.begin("esp-slidetag", false);
      prefs.clear();
      prefs.end();
      Serial.println("WIFI FORGOTTEN (BOOT button)");
    }
  }

  // Credentials: NVS first, optional compiled-in fallback second.
  prefs.begin("esp-slidetag", true);
  staSsid = prefs.getString("ssid", "");
  String staPass = prefs.getString("pass", "");
  prefs.end();
  if (!staSsid.length() && strlen(WIFI_SSID) > 0) { staSsid = WIFI_SSID; staPass = WIFI_PASS; }

  bool sta = false;
  if (staSsid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(250);
    sta = WiFi.status() == WL_CONNECTED;
    if (!sta) Serial.println("WIFI STA FAILED - falling back to setup AP");
  }
  if (sta) {
    apMode = false;
    logf("WIFI STA ssid %s ip %s\n", staSsid.c_str(), WiFi.localIP().toString().c_str());
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  } else {
    apMode = true;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_SSID);
    dnsServer.start(53, "*", WiFi.softAPIP());
    Serial.printf("WIFI SETUP AP %s ip %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  }
  MDNS.begin("esp-slidetag");

  server.on("/", HTTP_GET, handleRoot);
  server.on("/wifi", HTTP_GET, handleSetupPage);
  server.on("/setup", HTTP_POST, handleSetupSave);
  server.on("/forget", HTTP_POST, handleForget);
  server.on("/upload", HTTP_POST, handleUpload, handleUploadData);
  server.on("/send", HTTP_POST, handleSend);
  server.on("/test", HTTP_POST, handleTest);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/log", HTTP_GET, []() { server.send(200, "text/plain", logBuf); });
  server.on("/pagesize", HTTP_GET, []() {
    if (server.hasArg("bytes")) { int v = server.arg("bytes").toInt(); if (v >= 256 && v <= 8192) PAGE = v; }
    server.send(200, "text/plain", String("PAGE=") + String(PAGE));
  });
  server.onNotFound([]() {
    if (apMode) { // captive portal: everything lands on the setup page
      server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "not found");
    }
  });
  server.begin();
  lastStatus = apMode ? "setup mode: join AP " AP_SSID : "portal up";
  Serial.println("PORTAL UP");
}

void loop() {
  if (apMode) dnsServer.processNextRequest();
  server.handleClient();
  if (wantSend) {
    wantSend = false;
    g_writeFails = 0;
    g_sending = true;
    logf("SEND START\n");
    sendSlide(pendingBuf, pendingLen);
    logf("SEND DONE: %s\n", lastStatus.c_str());
    g_sending = false;
  }
  delay(2);
}
