#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <WiFiClientSecure.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <time.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>

#define FW_VERSION "2.0"

// =================================
// WIFI (default). Offline portal theke change korle flash-e save thake
// =================================

#define WIFI_SSID       "CSMrm"
#define WIFI_PASSWORD   "csm12345"

// WiFi koto ms na pele offline AP mode chalu hobe
#define WIFI_TIMEOUT_MS 15000

#define WIFI_FILE       "/wifi.txt"

// =================================
// OFFLINE ACCESS POINT (fallback)
// =================================

#define AP_SSID         "CSM-SmartHome"
#define AP_PASSWORD     "csm12345"      // minimum 8 character; chaile change koro

// WiFi setup page, OTA update page ar WiFi-r (AP chhara) control page-er login
#define ADMIN_USER      "admin"
#define ADMIN_PASS      AP_PASSWORD

// =================================
// FIREBASE CONFIGURATION
// =================================

#define API_KEY "AIzaSyATczBXkLVCVpaje7ejU-_rYPbSJx7LHOY"
#define DATABASE_URL "https://getespform-default-rtdb.firebaseio.com/"

// Firebase Authentication (website-er same Email/Password user)
#define USER_EMAIL      "admin@mohasin.bro.bd"
#define USER_PASSWORD   "samiya"

// =================================
// TELEGRAM (BotFather theke token, chat id nijer)
// "YOUR..." thakle Telegram bondho thakbe
// =================================

#define TELEGRAM_BOT_TOKEN  "YOUR_BOT_TOKEN"
#define TELEGRAM_CHAT_ID    "YOUR_CHAT_ID"

// =================================
// TIME
// =================================

// Bangladesh = UTC+6 (DST nei). Repeat schedule-er din ber korte lage.
#define TZ_OFFSET_S     (6 * 3600)
#define TIME_VALID_MIN  1700000000UL

// =================================
// RELAY CONFIGURATION
// =================================

// Board-er nijer LED (NodeMCU: GPIO2 / D4, Active LOW). Relay pin-er sathe milbe na.
#define LED_PIN 2
bool fsOk = false;

const uint8_t relayPins[4] = { D1, D2, D5, D6 };
bool relayStates[4]        = { false, false, false, false };
const char* relayKeys[4]   = { "relay1", "relay2", "relay3", "relay4" };

const char* STATUS_PATH  = "/relayStatus/";
const char* CONTROL_PATH = "/relayControl/";

bool statusPending[4]  = { true, true, true, true };
bool controlPending[4] = { false, false, false, false };

// Change-er source: 'w' website, 's' schedule/timer, 'a' offline AP, 'b' boot
char cloudSrc = 'w';

// =================================
// SCHEDULE CONFIGURATION
// =================================

// Website-er MAX_SLOTS er sathe mile thakte hobe
#define MAX_SCHED       20
#define SCHED_POLL_MS   15000
#define SCHED_GRACE_S   120
#define SCHED_FILE      "/sched.bin"

const char* SCHED_PATH = "/schedules";

// st: 'p' pending, 'd' done, 'm' missed (shudhu ekbar-er schedule-er jonno)
// mask: 0 = ekbar, 1..127 = repeat (bit0 = Sunday ... bit6 = Saturday)
struct Sched {
  bool     used;
  uint8_t  relay;        // 1..4
  bool     on;
  uint8_t  mask;
  uint32_t t;            // epoch seconds (UTC)
  uint32_t last;         // shesh kokhon run hoyeche (repeat)
  char     st;
  bool     syncPending;  // ekhono Firebase-e jay ni
};

Sched sched[MAX_SCHED];
bool schedDirty = false;
unsigned long lastSchedPoll = 0;
unsigned long lastSchedCheck = 0;
bool timeAnnounced = false;

// =================================
// ACTIVITY LOG + TELEGRAM QUEUES
// =================================

struct LogE {
  uint32_t t;
  uint8_t  relay;   // 0 = ESP chalu hoyeche
  bool     on;
  char     src;
};

#define LOG_Q 16
LogE logQ[LOG_Q];
uint8_t logHead = 0, logCount = 0;

#define TG_Q   6
#define TG_LEN 80
char tgQ[TG_Q][TG_LEN];
uint8_t tgHead = 0, tgCount = 0;
unsigned long lastTgTry = 0;
uint8_t tgFails = 0;
bool bootLogged = false;
bool bootTgSent = false;

// Device info
bool devPending = true;
String lastIp = "";

// =================================
// FIREBASE OBJECTS
// =================================

FirebaseData stream;
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

bool streamStarted = false;
bool firstSnapshot = true;
unsigned long lastStreamAttempt = 0;

// =================================
// WIFI CREDENTIALS (flash-e permanent)
// =================================

String wifiSsid = WIFI_SSID;
String wifiPass = WIFI_PASSWORD;
unsigned long restartAt = 0;

void loadWifi() {

  if (!LittleFS.exists(WIFI_FILE)) return;

  File f = LittleFS.open(WIFI_FILE, "r");
  if (!f) return;

  String s = f.readStringUntil('\n');
  String p = f.readStringUntil('\n');
  f.close();

  s.trim();
  p.trim();

  if (s.length() > 0 && s.length() <= 32) {
    wifiSsid = s;
    wifiPass = p;
  }
}

bool saveWifi(const String &s, const String &p) {

  File f = LittleFS.open(WIFI_FILE, "w");
  if (!f) return false;

  f.print(s);
  f.print('\n');
  f.print(p);
  f.print('\n');
  f.close();

  return true;
}

// =================================
// LOCAL WEB SERVER + CAPTIVE PORTAL + OTA
// =================================

IPAddress apIP(192, 168, 4, 1);
DNSServer dnsServer;
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;
bool apActive = false;

const char LOCAL_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CSM Smart Home</title>
<style>
body{margin:0 auto;font-family:system-ui,sans-serif;background:#0b0f17;color:#e8edf5;padding:16px;max-width:520px}
h1{font-size:1.1rem;margin:6px 0}
.note{font-size:.78rem;color:#f59e0b;margin-bottom:14px}
.g{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.c{background:#131a26;border:1px solid #222d3f;border-radius:14px;padding:12px}
.c.on{border-color:#22c55e}
.t{display:flex;justify-content:space-between;margin-bottom:10px;font-weight:600}
.s{font-size:.75rem;font-weight:700;color:#ef4444}
.c.on .s{color:#22c55e}
.b{display:grid;grid-template-columns:1fr 1fr;gap:6px}
button{border:0;border-radius:9px;padding:11px;color:#fff;font-weight:600;font-size:.9rem}
.n{background:#22c55e}.f{background:#ef4444}
.all{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:12px}
a{color:#4da3ff}
footer{text-align:center;color:#8190a8;font-size:.72rem;margin-top:18px}
</style></head><body>
<h1>CSM Smart Home Control</h1>
<div class="note">Sorasori ESP8266 theke control hocche (internet lage na)</div>
<div class="all"><button class="n" onclick="setAll(1)">ALL ON</button><button class="f" onclick="setAll(0)">ALL OFF</button></div>
<div class="g" id="g"></div>
<p style="margin-top:16px"><a href="/wifi">WiFi setup (notun WiFi naam o password)</a></p>
<footer>Developer: CSM Mohasin Alam</footer>
<script>
var g=document.getElementById('g');
for(var i=1;i<=4;i++){
  var d=document.createElement('div');d.className='c';d.id='c'+i;
  d.innerHTML='<div class="t"><span>Relay '+i+'</span><span class="s" id="s'+i+'">--</span></div><div class="b"><button class="n" onclick="setR('+i+',1)">ON</button><button class="f" onclick="setR('+i+',0)">OFF</button></div>';
  g.appendChild(d);
}
function draw(r){
  for(var i=1;i<=4;i++){
    var on=r[i-1]==1;
    document.getElementById('c'+i).className='c'+(on?' on':'');
    document.getElementById('s'+i).textContent=on?'ON':'OFF';
  }
}
function call(u){
  fetch(u).then(function(x){return x.json()}).then(function(j){draw(j.r)}).catch(function(){});
}
function setR(i,v){call('/api/set?i='+i+'&v='+v);}
function setAll(v){call('/api/all?v='+v);}
call('/api/state');
setInterval(function(){call('/api/state')},1500);
</script></body></html>
)rawliteral";

String htmlEscape(const String &s) {

  String o;

  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }

  return o;
}

// AP-te connected phone theke asle sorasori allow (AP password-i security).
// WiFi (LAN) theke asle admin login lagbe.
bool allowed() {

  if (apActive && server.client().localIP() == apIP) return true;

  if (server.authenticate(ADMIN_USER, ADMIN_PASS)) return true;

  server.requestAuthentication();
  return false;
}

// =================================
// ACTIVITY LOG
// =================================

void addLog(uint8_t relay, bool on, char src) {

  if (logCount >= LOG_Q) return;   // queue bhorti, notun entry fele dilam

  uint32_t t = (uint32_t)time(nullptr);
  if (t < TIME_VALID_MIN) t = 0;

  uint8_t idx = (logHead + logCount) % LOG_Q;
  logQ[idx].t = t;
  logQ[idx].relay = relay;
  logQ[idx].on = on;
  logQ[idx].src = src;
  logCount++;
}

// =================================
// TELEGRAM
// =================================

bool telegramEnabled() {
  return strncmp(TELEGRAM_BOT_TOKEN, "YOUR", 4) != 0 &&
         strncmp(TELEGRAM_CHAT_ID, "YOUR", 4) != 0;
}

void queueTelegram(const char* text) {

  if (!telegramEnabled()) return;
  if (tgCount >= TG_Q) return;

  uint8_t idx = (tgHead + tgCount) % TG_Q;
  strncpy(tgQ[idx], text, TG_LEN - 1);
  tgQ[idx][TG_LEN - 1] = 0;
  tgCount++;
}

String urlEncode(const String &s) {

  String o;
  char buf[4];

  for (size_t i = 0; i < s.length(); i++) {

    uint8_t c = (uint8_t)s[i];

    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      o += (char)c;
    } else {
      snprintf(buf, sizeof(buf), "%%%02X", c);
      o += buf;
    }
  }

  return o;
}

bool sendTelegramNow(const char* text) {

  BearSSL::WiFiClientSecure client;
  client.setInsecure();               // certificate check nei (RAM bachate)
  client.setBufferSizes(512, 512);
  client.setTimeout(5000);

  if (!client.connect("api.telegram.org", 443)) return false;

  String req = String("GET /bot") + TELEGRAM_BOT_TOKEN +
               "/sendMessage?chat_id=" + TELEGRAM_CHAT_ID +
               "&text=" + urlEncode(text) +
               " HTTP/1.1\r\nHost: api.telegram.org\r\nConnection: close\r\n\r\n";

  client.print(req);

  String line = client.readStringUntil('\n');
  client.stop();

  return line.indexOf(" 200") > 0;
}

void processTelegram() {

  if (tgCount == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastTgTry < 3000) return;
  if (ESP.getFreeHeap() < 18000) return;   // RAM kom hole Firebase-er jonno chhere dai

  lastTgTry = millis();

  if (sendTelegramNow(tgQ[tgHead])) {
    tgFails = 0;
    tgHead = (tgHead + 1) % TG_Q;
    tgCount--;
  } else {
    tgFails++;
    Serial.println("Telegram send failed.");

    if (tgFails >= 3) {   // 3 bar fail hole message fele dai
      tgFails = 0;
      tgHead = (tgHead + 1) % TG_Q;
      tgCount--;
    }
  }
}

const char* srcName(char s) {
  if (s == 'w') return "Website";
  if (s == 's') return "Schedule/Timer";
  if (s == 'a') return "Offline AP";
  return "ESP";
}

// =================================
// RELAY CONTROL
// =================================

void setRelay(uint8_t index, bool state, char src) {

  if (index >= 4) return;

  bool changed = (relayStates[index] != state);

  relayStates[index] = state;

  // Active LOW relay module: LOW = ON, HIGH = OFF
  digitalWrite(relayPins[index], state ? LOW : HIGH);

  statusPending[index] = true;

  Serial.printf("Relay %d: %s (%c)\n", index + 1, state ? "ON" : "OFF", src);

  if (changed) {

    addLog(index + 1, state, src);

    if (src != 'b') {
      char msg[TG_LEN];
      snprintf(msg, sizeof(msg), "Relay %d %s (%s)", index + 1, state ? "ON" : "OFF", srcName(src));
      queueTelegram(msg);
    }
  }
}

// Firebase theke asha command
void setRelayFromCloud(uint8_t index, bool state) {

  if (index >= 4) return;

  // Local change ekhono Firebase-e jay ni: purano cloud value diye overwrite kori na
  if (controlPending[index]) return;

  if (relayStates[index] == state) return;

  setRelay(index, state, cloudSrc);
}

// Offline AP page ba schedule theke asha command
void setRelayLocal(uint8_t index, bool state, char src) {

  if (index >= 4) return;

  setRelay(index, state, src);
  controlPending[index] = true;   // internet thakle /relayControl-e pathabo
}

// =================================
// SCHEDULE STORAGE (LittleFS)
// =================================

void saveSchedules() {

  File f = LittleFS.open(SCHED_FILE, "w");

  if (!f) {
    Serial.println("Schedule file save kora gelo na.");
    schedDirty = false;
    return;
  }

  uint8_t magic = 0xC6;
  f.write(&magic, 1);
  f.write((const uint8_t*)sched, sizeof(sched));
  f.close();

  schedDirty = false;
}

void loadSchedules() {

  if (!LittleFS.exists(SCHED_FILE)) return;

  File f = LittleFS.open(SCHED_FILE, "r");
  if (!f) return;

  if (f.size() == 1 + sizeof(sched)) {

    uint8_t magic = 0;
    f.read(&magic, 1);

    if (magic == 0xC6) {
      f.read((uint8_t*)sched, sizeof(sched));
    }
  }

  f.close();

  int count = 0;

  for (int i = 0; i < MAX_SCHED; i++) {

    if (sched[i].used &&
        (sched[i].relay < 1 || sched[i].relay > 4 || sched[i].mask > 127 ||
         (sched[i].st != 'p' && sched[i].st != 'd' && sched[i].st != 'm'))) {
      sched[i].used = false;
    }

    if (sched[i].used) count++;
  }

  Serial.printf("Saved schedule loaded: %d\n", count);
}

// "relay,on,epoch,status,mask,last" string theke Sched
bool parseSched(const char* s, Sched &e) {

  int r = 0, on = 0, mask = 0;
  unsigned long t = 0, last = 0;
  char st = 0;

  int n = sscanf(s, "%d,%d,%lu,%c,%d,%lu", &r, &on, &t, &st, &mask, &last);

  if (n < 4) return false;

  if (r < 1 || r > 4) return false;
  if (on != 0 && on != 1) return false;
  if (t == 0) return false;
  if (st != 'p' && st != 'd' && st != 'm') return false;
  if (mask < 0 || mask > 127) return false;

  e.used = true;
  e.relay = (uint8_t)r;
  e.on = (on == 1);
  e.mask = (uint8_t)mask;
  e.t = (uint32_t)t;
  e.last = (n >= 6) ? (uint32_t)last : 0;
  e.st = st;
  e.syncPending = false;

  return true;
}

void encodeSched(const Sched &s, char* out, size_t len) {
  snprintf(out, len, "%d,%d,%lu,%c,%d,%lu",
           s.relay, s.on ? 1 : 0, (unsigned long)s.t, s.st,
           s.mask, (unsigned long)s.last);
}

// =================================
// SCHEDULE: FIREBASE -> ESP (poll)
// =================================

void pollSchedules() {

  if (!Firebase.ready()) return;

  if (lastSchedPoll != 0 && millis() - lastSchedPoll < SCHED_POLL_MS) return;

  lastSchedPoll = millis();

  if (!Firebase.RTDB.get(&fbdo, SCHED_PATH)) {
    Serial.print("Schedule read failed: ");
    Serial.println(fbdo.errorReason());
    return;   // local schedule jemon ache temon thakbe
  }

  FirebaseJson* json = nullptr;

  if (fbdo.dataTypeEnum() == fb_esp_rtdb_data_type_json) {
    json = fbdo.to<FirebaseJson*>();
  }
  // json == nullptr hole Firebase-e kono schedule nei

  for (int i = 0; i < MAX_SCHED; i++) {

    Sched e = { false, 0, false, 0, 0, 0, 'p', false };
    bool have = false;

    if (json != nullptr) {

      char key[8];
      snprintf(key, sizeof(key), "s%d", i + 1);

      FirebaseJsonData result;
      json->get(result, key);

      if (result.success && result.type == "string") {
        have = parseSched(result.stringValue.c_str(), e);
      }
    }

    Sched &l = sched[i];

    if (have) {

      bool same = l.used && l.relay == e.relay && l.on == e.on &&
                  l.t == e.t && l.mask == e.mask;

      if (!same) {
        // Notun ba change kora schedule
        l = e;
        schedDirty = true;

      } else if (l.mask) {
        // Repeat schedule: shudhu "last" milai
        if (l.last > e.last) {
          if (!l.syncPending) {
            l.syncPending = true;
            schedDirty = true;
          }
        } else if (e.last > l.last) {
          l.last = e.last;
          l.syncPending = false;
          schedDirty = true;
        } else if (l.syncPending) {
          l.syncPending = false;
          schedDirty = true;
        }

      } else {
        // Ekbar-er schedule
        if (l.st != 'p' && e.st == 'p') {
          // ESP run korse, kintu Firebase-e ekhono pending
          if (!l.syncPending) {
            l.syncPending = true;
            schedDirty = true;
          }

        } else if (l.st != e.st) {
          l.st = e.st;
          l.syncPending = false;
          schedDirty = true;

        } else if (l.syncPending) {
          l.syncPending = false;
          schedDirty = true;
        }
      }

    } else if (l.used) {
      // Website theke delete kora hoyeche
      l.used = false;
      l.syncPending = false;
      schedDirty = true;
    }
  }
}

// =================================
// SCHEDULE: RUN ON TIME
// =================================

void checkSchedules() {

  if (millis() - lastSchedCheck < 1000) return;
  lastSchedCheck = millis();

  uint32_t now = (uint32_t)time(nullptr);

  // Ekhono sothik shomoy pai ni (NTP sync hoyni)
  if (now < TIME_VALID_MIN) return;

  if (!timeAnnounced) {
    timeAnnounced = true;
    Serial.print("Time synced (epoch): ");
    Serial.println(now);
  }

  uint32_t localNow = now + TZ_OFFSET_S;
  uint32_t today = localNow / 86400UL;
  uint32_t tod = localNow % 86400UL;
  int dow = (int)((today + 4) % 7);          // 0 = Sunday

  for (int i = 0; i < MAX_SCHED; i++) {

    Sched &s = sched[i];

    if (!s.used) continue;

    if (s.mask) {
      // ---------- Repeat schedule ----------
      if (today < (s.t + TZ_OFFSET_S) / 86400UL) continue;   // shuru-r din hoyni
      if (!(s.mask & (1 << dow))) continue;

      uint32_t sTod = (s.t + TZ_OFFSET_S) % 86400UL;

      if (tod < sTod) continue;
      if (tod - sTod > SCHED_GRACE_S) continue;
      if (s.last && (s.last + TZ_OFFSET_S) / 86400UL == today) continue;   // ajke already run

      Serial.printf("Repeat schedule %d run: Relay %d -> %s\n",
                    i + 1, s.relay, s.on ? "ON" : "OFF");

      setRelayLocal(s.relay - 1, s.on, 's');
      s.last = now;
      s.syncPending = true;
      schedDirty = true;

    } else {
      // ---------- Ekbar-er schedule ----------
      if (s.st != 'p') continue;
      if (now < s.t) continue;

      if (now - s.t <= SCHED_GRACE_S) {

        Serial.printf("Schedule %d run: Relay %d -> %s\n",
                      i + 1, s.relay, s.on ? "ON" : "OFF");

        setRelayLocal(s.relay - 1, s.on, 's');
        s.st = 'd';

      } else {

        Serial.printf("Schedule %d missed (shomoy onek age).\n", i + 1);
        s.st = 'm';
      }

      s.syncPending = true;
      schedDirty = true;
    }
  }
}

// =================================
// SEND PENDING DATA TO FIREBASE (ek loop-e ekta write)
// =================================

void sendPending() {

  if (!Firebase.ready()) return;

  // 1) Local/schedule change /relayControl-e
  for (int i = 0; i < 4; i++) {

    if (!controlPending[i]) continue;

    String path = String(CONTROL_PATH) + relayKeys[i];

    if (Firebase.RTDB.setBool(&fbdo, path.c_str(), relayStates[i])) {
      controlPending[i] = false;
    } else {
      Serial.print("Control write failed: ");
      Serial.println(fbdo.errorReason());
    }

    return;
  }

  // 2) Asol relay status /relayStatus-e
  for (int i = 0; i < 4; i++) {

    if (!statusPending[i]) continue;

    String path = String(STATUS_PATH) + relayKeys[i];

    if (Firebase.RTDB.setBool(&fbdo, path.c_str(), relayStates[i])) {
      statusPending[i] = false;
    } else {
      Serial.print("Status write failed: ");
      Serial.println(fbdo.errorReason());
    }

    return;
  }

  // 3) Schedule status /schedules-e
  for (int i = 0; i < MAX_SCHED; i++) {

    if (!sched[i].used || !sched[i].syncPending) continue;

    char val[56];
    encodeSched(sched[i], val, sizeof(val));

    String path = String(SCHED_PATH) + "/s" + String(i + 1);

    if (Firebase.RTDB.setString(&fbdo, path.c_str(), val)) {
      sched[i].syncPending = false;
      schedDirty = true;
    } else {
      Serial.print("Schedule status write failed: ");
      Serial.println(fbdo.errorReason());
    }

    return;
  }

  // 4) Device info /deviceInfo-e
  if (devPending && WiFi.status() == WL_CONNECTED) {

    FirebaseJson j;
    j.set("ip", WiFi.localIP().toString());
    j.set("fw", FW_VERSION);

    if (Firebase.RTDB.updateNode(&fbdo, "/deviceInfo", &j)) {
      devPending = false;
    } else {
      Serial.print("Device info write failed: ");
      Serial.println(fbdo.errorReason());
    }

    return;
  }

  // 5) Activity log /activityLog-e
  if (logCount > 0) {

    LogE &l = logQ[logHead];

    uint32_t t = l.t;

    if (t == 0) {
      uint32_t n = (uint32_t)time(nullptr);
      if (n < TIME_VALID_MIN) return;   // shomoy na pawa porjonto opekkha
      t = n;
    }

    String key = String(t) + "_" + String(l.relay);
    String path = String("/activityLog/") + key;

    char val[40];
    snprintf(val, sizeof(val), "%lu,%d,%d,%c",
             (unsigned long)t, l.relay, l.on ? 1 : 0, l.src);

    if (Firebase.RTDB.setString(&fbdo, path.c_str(), val)) {
      logHead = (logHead + 1) % LOG_Q;
      logCount--;
    } else {
      Serial.print("Log write failed: ");
      Serial.println(fbdo.errorReason());
    }

    return;
  }
}

// =================================
// LOCAL SERVER HANDLERS
// =================================

String stateJson() {

  String s = "{\"r\":[";

  for (int i = 0; i < 4; i++) {
    s += relayStates[i] ? "1" : "0";
    if (i < 3) s += ",";
  }

  s += "]}";
  return s;
}

void handleRoot() {

  if (!allowed()) return;

  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html", LOCAL_PAGE);
}

void handleState() {

  if (!allowed()) return;

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", stateJson());
}

void handleSet() {

  if (!allowed()) return;

  int i = server.arg("i").toInt();   // 1..4
  int v = server.arg("v").toInt();   // 0 or 1

  if (i >= 1 && i <= 4) {
    setRelayLocal(i - 1, v == 1, 'a');
  }

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", stateJson());
}

void handleAll() {

  if (!allowed()) return;

  bool v = (server.arg("v").toInt() == 1);

  for (int i = 0; i < 4; i++) {
    setRelayLocal(i, v, 'a');
  }

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", stateJson());
}

// ---------- WiFi setup page ----------

void handleWifi() {

  if (!allowed()) return;

  String h;
  h.reserve(1800);

  h += F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
         "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
         "<title>WiFi Setup</title><style>"
         "body{margin:0 auto;font-family:system-ui,sans-serif;background:#0b0f17;color:#e8edf5;padding:16px;max-width:520px}"
         "h1{font-size:1.1rem}input{width:100%;box-sizing:border-box;padding:12px;margin:6px 0 12px;border-radius:10px;border:1px solid #222d3f;background:#18212f;color:#e8edf5;font-size:1rem}"
         "button{width:100%;border:0;border-radius:10px;padding:13px;background:#4da3ff;color:#fff;font-weight:600;font-size:1rem}"
         ".n{font-size:.8rem;color:#8190a8}a{color:#4da3ff}"
         "</style></head><body><h1>WiFi Setup</h1><p class=\"n\">Ekhon save kora WiFi: <b>");
  h += htmlEscape(wifiSsid);
  h += F("</b></p><form method=\"POST\" action=\"/wifi/save\">"
         "WiFi naam (SSID)<input name=\"ssid\" maxlength=\"32\" required>"
         "Password (open WiFi hole khali rakho)<input name=\"pass\" type=\"password\" maxlength=\"63\">"
         "<button type=\"submit\">Save kore restart koro</button></form>"
         "<p class=\"n\">Save hole ESP restart hoy ar ei WiFi-te connect hoy. Password ba naam vul hole 15 second por "
         "<b>" AP_SSID "</b> abar chalu hobe, tokhon abar eikhane eshe thik koro. "
         "Notun WiFi paltano porjonto eta permanent save thake.</p>"
         "<p><a href=\"/\">&larr; Control page</a></p></body></html>");

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html", h);
}

void handleWifiSave() {

  if (!allowed()) return;

  String s = server.arg("ssid");
  String p = server.arg("pass");

  s.trim();

  if (s.length() < 1 || s.length() > 32 || (p.length() != 0 && (p.length() < 8 || p.length() > 63))) {
    server.send(400, "text/plain",
                "SSID 1-32 character, password khali ba 8-63 character hote hobe.");
    return;
  }

  if (!saveWifi(s, p)) {
    server.send(500, "text/plain", "Flash-e save kora gelo na.");
    return;
  }

  server.send(200, "text/html",
              String("<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
                     "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"></head>"
                     "<body style=\"font-family:system-ui;background:#0b0f17;color:#e8edf5;padding:20px\">"
                     "<h2>Save hoyeche</h2><p>ESP restart hocche. Notun WiFi-te connect hobe.</p></body></html>"));

  restartAt = millis() + 1500;
}

// Je kono onno address (captive portal detect) -> control page-e pathai
void handleNotFound() {

  if (apActive && server.client().localIP() == apIP) {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
    return;
  }

  server.send(404, "text/plain", "Not found");
}

// =================================
// ACCESS POINT START / STOP
// =================================

void startAP() {

  if (apActive) return;

  Serial.println("Offline AP mode chalu hocche...");

  WiFi.mode(WIFI_AP_STA);   // STA o router-e abar connect howar chesta korbe
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID, AP_PASSWORD);

  // Sob domain apnar IP-te pathao (captive portal)
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", apIP);

  apActive = true;

  Serial.print("AP SSID: ");
  Serial.println(AP_SSID);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());
}

void stopAP() {

  if (!apActive) return;

  Serial.println("WiFi fire ashche, AP mode bondho hocche.");

  dnsServer.stop();
  WiFi.softAPdisconnect(true);

  apActive = false;
}

// =================================
// WIFI FALLBACK MANAGER
// =================================

unsigned long wifiLostSince = 0;
unsigned long lastWifiRetry = 0;
unsigned long lastWifiDbg = 0;
#define WIFI_RETRY_MS 30000

void manageWiFiFallback() {

  if (WiFi.status() == WL_CONNECTED) {

    wifiLostSince = 0;

    // Keu AP-te connected thakle bondho kori na
    if (apActive && WiFi.softAPgetStationNum() == 0) {
      stopAP();
    }

    // IP change hole Firebase-e abar pathao
    String ip = WiFi.localIP().toString();

    if (ip != lastIp) {
      lastIp = ip;
      devPending = true;
    }

  } else {

    if (wifiLostSince == 0) {
      wifiLostSince = millis();
    }

    if (!apActive && millis() - wifiLostSince >= WIFI_TIMEOUT_MS) {
      startAP();
    }

    // WiFi (ba hotspot) pore chalu holeo jate abar connect hoy:
    // ESP8266 SDK prothom bar SSID khuje na pele nijei ar chesta kore na,
    // tai ekhane nijer theke prottek WIFI_RETRY_MS por abar begin() kori.
    // WL_IDLE_STATUS mane ekhono connect hocche, tokhon beghat kori na.
    wl_status_t st = WiFi.status();

    if (millis() - lastWifiDbg >= 5000) {
      lastWifiDbg = millis();
      // 0 = connect hocche, 1 = SSID paoa jay ni, 4 = connect hoyni,
      // 5 = connection hariye gelo, 6 = password vul, 7 = disconnected
      Serial.printf("WiFi status: %d (SSID: %s)\n", (int)st, wifiSsid.c_str());
    }

    if (st != WL_IDLE_STATUS && millis() - lastWifiRetry >= WIFI_RETRY_MS) {
      lastWifiRetry = millis();
      Serial.println("WiFi abar connect-er chesta...");
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    }
  }
}

// =================================
// PROCESS JSON SNAPSHOT
// =================================

void processJSON(FirebaseJson* json) {

  if (json == nullptr) return;

  FirebaseJsonData result;

  for (int i = 0; i < 4; i++) {

    json->get(result, relayKeys[i]);

    if (result.success && result.type == "boolean") {
      setRelayFromCloud(i, result.boolValue);
    }
  }
}

// =================================
// FIREBASE STREAM CALLBACK
// =================================

void streamCallback(FirebaseStream data) {

  String path = data.dataPath();

  Serial.println("--------------------");
  Serial.print("Stream path: ");
  Serial.println(data.streamPath());
  Serial.print("Data path: ");
  Serial.println(path);
  Serial.print("Data type: ");
  Serial.println(data.dataType());

  // Boot-er por prothom snapshot = ESP chalu hoye purano state niche, "ESP" source
  if (firstSnapshot) {
    cloudSrc = 'b';
  }

  // Individual Boolean update
  if (data.dataTypeEnum() == fb_esp_rtdb_data_type_boolean) {

    bool value = data.to<bool>();

    for (int i = 0; i < 4; i++) {

      String expectedPath = "/";
      expectedPath += relayKeys[i];

      if (path == expectedPath) {
        setRelayFromCloud(i, value);
        break;
      }
    }
  }

  // Initial JSON snapshot / multi-key update (ALL ON / ALL OFF)
  else if (data.dataTypeEnum() == fb_esp_rtdb_data_type_json) {

    FirebaseJson* json = data.to<FirebaseJson*>();
    processJSON(json);
  }

  cloudSrc = 'w';
  firstSnapshot = false;
}

// =================================
// STREAM TIMEOUT CALLBACK
// =================================

void streamTimeoutCallback(bool timeout) {

  if (timeout) {
    Serial.println("Firebase stream timeout.");
  }

  if (!stream.httpConnected()) {
    Serial.print("Stream error: ");
    Serial.println(stream.errorReason());
  }
}

// =================================
// SETUP
// =================================

void setup() {

  Serial.begin(115200);

  Serial.println();
  Serial.println("ESP8266 Smart Home Starting... FW " FW_VERSION);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);   // LED bondho

  // Relay OFF during startup
  for (int i = 0; i < 4; i++) {
    digitalWrite(relayPins[i], HIGH);
    pinMode(relayPins[i], OUTPUT);
  }

  // Flash file system: saved schedule + saved WiFi
  fsOk = LittleFS.begin();

  if (fsOk) {
    loadWifi();
    loadSchedules();
  } else {
    Serial.println("LittleFS mount hoyni. Schedule ar WiFi save hobe na.");
  }

  // Local server routes
  server.on("/", handleRoot);
  server.on("/api/state", handleState);
  server.on("/api/set", handleSet);
  server.on("/api/all", handleAll);
  server.on("/wifi", HTTP_GET, handleWifi);
  server.on("/wifi/save", HTTP_POST, handleWifiSave);
  server.onNotFound(handleNotFound);

  // OTA firmware update page: http://<ESP IP>/update  (login: admin / AP password)
  httpUpdater.setup(&server, "/update", ADMIN_USER, ADMIN_PASS);

  server.begin();

  // Connect Wi-Fi
  WiFi.persistent(false);               // flash-e bar bar likhbe na
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // WiFi power-save off, response druto hoy
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());

  Serial.print("Connecting WiFi: ");
  Serial.println(wifiSsid);

  unsigned long t0 = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) {
    delay(100);
    digitalWrite(LED_PIN, ((millis() / 100) % 2) ? HIGH : LOW);   // druto jhilik
    server.handleClient();
    if ((millis() / 300) % 2 == 0) Serial.print(".");
  }

  Serial.println();

  lastWifiRetry = millis();   // prothom retry setup-er por 30 second pore

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println("WiFi Connected!");
    Serial.print("IP Address: ");
    Serial.println(WiFi.localIP());

  } else {

    Serial.println("WiFi connect hoyni.");
    startAP();
  }

  // Internet time (UTC epoch). WiFi pele nijei sync hobe.
  configTime(0, 0, "pool.ntp.org", "time.google.com");

  // Firebase configuration
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;

  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;

  config.token_status_callback = tokenStatusCallback;

  config.timeout.networkReconnect = 10000;
  config.timeout.socketConnection = 10000;
  config.timeout.serverResponse = 10000;
  config.timeout.rtdbKeepAlive = 45000;
  config.timeout.rtdbStreamReconnect = 1000;

  // SSL buffers for ESP8266 (RAM kom, tai chhoto rakha)
  stream.setBSSLBufferSize(2048, 1024);
  fbdo.setBSSLBufferSize(1024, 512);

  Firebase.reconnectWiFi(true);
  Firebase.begin(&config, &auth);

  Firebase.RTDB.setStreamCallback(&stream, streamCallback, streamTimeoutCallback);

  Serial.println("Firebase initialized.");
}

// =================================
// MAIN LOOP
// =================================

// =================================
// STATUS LED (board-er nijer LED)
//
//  Ek-dhoroner jhilik:
//   dhire ekbar choto jhilik (3 sec por por) = sob thik
//   druto jhilik (continuous)                = WiFi / Firebase connect hocche
//   N ta jhilik, tarpor biram, abar repeat   = error code N
//  Jhilik lomba (AP mode chalu thakle)       = error code-er jhilik boro hoye jay
//
//   1 = WiFi naam (SSID) paoa jay ni
//   2 = WiFi password vul / connect hoyni
//   3 = WiFi connection hariye geche
//   4 = WiFi ache kintu Firebase login/internet nei
//   5 = Firebase ache kintu relay stream chalu hoyni
//   6 = Flash file system (LittleFS) mount hoyni
//   7 = RAM onek kom (10000 byte-er niche)
// =================================

int currentLedCode = -1;
unsigned long lastLedEval = 0;

int evalLedCode() {

  if (ESP.getFreeHeap() < 10000) return 7;

  wl_status_t st = WiFi.status();

  if (st != WL_CONNECTED) {

    if (st == WL_IDLE_STATUS) return -1;                       // connect hocche
    if (st == WL_NO_SSID_AVAIL) return 1;
    if (st == WL_WRONG_PASSWORD || st == WL_CONNECT_FAILED) return 2;
    return 3;                                                  // lost / disconnected
  }

  if (!Firebase.ready()) {
    return (millis() > 60000UL) ? 4 : -1;
  }

  if (!streamStarted) {
    return (millis() > 75000UL) ? 5 : -1;
  }

  if (!fsOk) return 6;

  return 0;
}

void updateLed() {

  if (millis() - lastLedEval >= 500) {
    lastLedEval = millis();
    currentLedCode = evalLedCode();
  }

  bool on = false;
  unsigned long m = millis();

  if (currentLedCode < 0) {

    on = ((m / 100) % 2) == 0;                      // druto jhilik

  } else if (currentLedCode == 0) {

    on = (m % 3000) < 60;                           // dhire choto jhilik

  } else {

    unsigned long onMs = apActive ? 500 : 150;      // AP chalu thakle lomba jhilik
    unsigned long offMs = 250;
    unsigned long step = onMs + offMs;
    unsigned long cycle = (unsigned long)currentLedCode * step + 1500;
    unsigned long pos = m % cycle;

    if (pos < (unsigned long)currentLedCode * step) {
      on = (pos % step) < onMs;
    }
  }

  digitalWrite(LED_PIN, on ? LOW : HIGH);           // Active LOW
}

unsigned long lastHeapPrint = 0;

void loop() {

  updateLed();

  manageWiFiFallback();

  if (apActive) {
    dnsServer.processNextRequest();
  }

  server.handleClient();

  // Schedule shomoy hoyeche kina (internet na thakleo kaj kore)
  checkSchedules();

  // Boot-er por shomoy pele "ESP chalu hoyeche" log
  if (!bootLogged && (uint32_t)time(nullptr) >= TIME_VALID_MIN) {
    bootLogged = true;
    addLog(0, false, 'b');
  }

  if (Firebase.ready() && !streamStarted) {

    if (millis() - lastStreamAttempt >= 5000 || lastStreamAttempt == 0) {

      lastStreamAttempt = millis();

      Serial.println("Starting Firebase stream...");

      if (Firebase.RTDB.beginStream(&stream, "/relayControl")) {

        streamStarted = true;

        Serial.println("========================");
        Serial.println("FIREBASE STREAM CONNECTED");
        Serial.println("========================");

      } else {

        Serial.print("Stream start failed: ");
        Serial.println(stream.errorReason());
      }
    }
  }

  // Pending change Firebase-e pathao (internet thakle)
  if (streamStarted) {
    sendPending();
  }

  // Firebase theke notun schedule pao (internet thakle)
  pollSchedules();

  // Boot Telegram message (ekbar)
  if (!bootTgSent && Firebase.ready() && WiFi.status() == WL_CONNECTED) {
    bootTgSent = true;
    char msg[TG_LEN];
    snprintf(msg, sizeof(msg), "ESP chalu hoyeche. IP: %s", WiFi.localIP().toString().c_str());
    queueTelegram(msg);
  }

  processTelegram();

  // Schedule badle flash-e save
  if (schedDirty) {
    saveSchedules();
  }

  if (restartAt != 0 && millis() > restartAt) {
    ESP.restart();
  }

  if (millis() - lastHeapPrint > 30000) {
    lastHeapPrint = millis();
    Serial.printf("Free heap: %u\n", ESP.getFreeHeap());
  }

  yield();
}
