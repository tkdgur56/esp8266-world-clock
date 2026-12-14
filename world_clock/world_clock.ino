#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <LittleFS.h>
#include <time.h>

// ================= [사용자 설정 영역] =================
const char* WIFI_SSID = "403CLASS";
const char* WIFI_PASS = "403CLASS";

// 고정 IP가 필요할 때만 아래 값 수정 후 setup()의 WiFi.config 주석 해제
IPAddress local_IP(192, 168, 35, 200);
IPAddress gateway(192, 168, 35, 1);
IPAddress subnet(255, 255, 255, 0);
IPAddress primaryDNS(8, 8, 8, 8);
IPAddress secondaryDNS(1, 1, 1, 1);
// ======================================================

#define BUZZER_PIN D6 // GPIO12

LiquidCrystal_I2C lcd(0x27, 16, 2); // 화면 안 뜨면 0x3F로 변경
ESP8266WebServer server(80);

const int MAX_CITIES = 5;

struct CityInfo {
  String queryName;
  String foundName;
  String code;
  double lat = 0.0;
  double lon = 0.0;
  long utcOffsetSec = 0;
  float temp = 0.0f;
  float humi = 0.0f;
  bool valid = false;
};

CityInfo cities[MAX_CITIES];
int cityCount = 0;
int currentIdx = 0;

bool slideEnabled = true;
unsigned long slideIntervalSec = 10; // 기본 순환 간격: 10초
unsigned long lastSlideMs = 0;

time_t baseUtcEpoch = 0;
unsigned long baseMillis = 0;
unsigned long lastLcdTick = 0;
unsigned long lastWeatherFetch = 0;

const unsigned long WEATHER_INTERVAL = 5UL * 60UL * 1000UL; // 정상 갱신 주기: 5분
const unsigned long RETRY_INTERVAL   = 30UL * 1000UL;       // 실패 시 재시도 주기: 30초
unsigned long weatherInterval = WEATHER_INTERVAL;

String urlEncodeCity(const String& s);
String htmlEscape(const String& s);
String makeCityCode(const String& name);
void loadConfig();
void saveConfig();
bool fetchCityFull(const String& query, CityInfo& out);
bool fetchWeatherOnly(CityInfo& c);
bool refreshAllCities();
time_t getCityEpoch(int idx);
void printLcdNow();
void handleRoot();
void handleAdd();
void handleDelete();
void handleSelect();
void handleSlide();
void handlePortalRedirect();
void playBeepLoud();

void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(false);
  delay(200);
  pinMode(BUZZER_PIN, OUTPUT);

  // 저장된 도시 목록 및 슬라이드 설정 불러오기
  if (LittleFS.begin()) {
    loadConfig();
  }
  if (cityCount == 0) {
    // 최초 실행 시 기본 순환 도시 3개 등록
    cities[0].queryName = "Seoul";
    cities[1].queryName = "Tokyo";
    cities[2].queryName = "New York";
    cityCount = 3;
    saveConfig();
  }

  Wire.begin(D2, D1); // SDA=D2, SCL=D1
  lcd.init();
  lcd.backlight();

  lcd.setCursor(0, 0);
  lcd.print("WiFi Connecting.");
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);

  // 고정 IP를 쓰고 싶을 때만 아래 줄 주석 해제
  // WiFi.config(local_IP, gateway, subnet, primaryDNS, secondaryDNS);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    yield();
  }

  String ipStr = WiFi.localIP().toString();
  Serial.println();
  Serial.print("http://");
  Serial.println(ipStr);

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Connect IP:");
  lcd.setCursor(0, 1);
  lcd.print(ipStr);
  tone(BUZZER_PIN, 2700, 180);
  delay(4000);

  // NTP 동기화 (UTC 기준)
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Syncing NTP...");
  configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");

  time_t nowCheck = time(nullptr);
  int retry = 0;
  while (nowCheck < 1700000000 && retry < 40) {
    delay(250);
    yield();
    nowCheck = time(nullptr);
    retry++;
  }

  // 웹 라우팅 등록
  server.on("/", HTTP_GET, handleRoot);
  server.on("/add", HTTP_GET, handleAdd);
  server.on("/search", HTTP_GET, handleAdd);
  server.on("/delete", HTTP_GET, handleDelete);
  server.on("/select", HTTP_GET, handleSelect);
  server.on("/slide", HTTP_GET, handleSlide);
  server.on("/generate_204", HTTP_ANY, handlePortalRedirect);
  server.on("/hotspot-detect.html", HTTP_ANY, handlePortalRedirect);
  server.on("/fwlink", HTTP_ANY, handlePortalRedirect);
  server.onNotFound(handlePortalRedirect);
  server.begin();

  // 등록된 도시들 초기 로드
  int okCount = 0;
  for (int i = 0; i < cityCount; i++) {
    lcd.clear();
    lcd.setCursor(0, 0);
    char msg[17];
    snprintf(msg, sizeof(msg), "Loading (%d/%d)...", i + 1, cityCount);
    lcd.print(msg);
    lcd.setCursor(0, 1);
    lcd.print(cities[i].queryName.substring(0, 16));

    if (fetchCityFull(cities[i].queryName, cities[i])) {
      okCount++;
    }
    yield();
  }

  lastWeatherFetch = millis();
  lastSlideMs = millis();
  lastLcdTick = millis();

  if (okCount > 0) {
    currentIdx = 0;
    for (int i = 0; i < cityCount; i++) {
      if (cities[i].valid) {
        currentIdx = i;
        break;
      }
    }
    weatherInterval = WEATHER_INTERVAL;
    printLcdNow();
  } else {
    weatherInterval = RETRY_INTERVAL;
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Load Failed");
    lcd.setCursor(0, 1);
    lcd.print("Retry in 30s...");
  }
}

void loop() {
  server.handleClient();
  yield();

  unsigned long nowMs = millis();

  // 5초마다 시리얼 모니터에 웹사이트 주소만 출력
  static unsigned long lastIpPrint = 0;
  if (nowMs - lastIpPrint >= 5000) {
    lastIpPrint = nowMs;
    Serial.print("http://");
    Serial.println(WiFi.localIP().toString());
  }

  // 여러 도시 자동 순환 (네트워크 통신 없이 즉시 전환)
  if (slideEnabled && cityCount > 1 && (nowMs - lastSlideMs >= slideIntervalSec * 1000UL)) {
    lastSlideMs = nowMs;
    for (int step = 1; step <= cityCount; step++) {
      int nextIdx = (currentIdx + step) % cityCount;
      if (cities[nextIdx].valid) {
        currentIdx = nextIdx;
        lastLcdTick = nowMs;
        printLcdNow();
        break;
      }
    }
  }

  // 1초마다 LCD 시계 갱신
  if (cityCount > 0 && cities[currentIdx].valid && (nowMs - lastLcdTick >= 1000)) {
    lastLcdTick = nowMs;
    printLcdNow();
  }

  // 5분 주기 날씨 갱신 (실패 시 30초 뒤 재시도)
  if (nowMs - lastWeatherFetch >= weatherInterval) {
    lastWeatherFetch = nowMs;
    if (refreshAllCities()) {
      weatherInterval = WEATHER_INTERVAL;
      lastLcdTick = nowMs;
      printLcdNow();
    } else {
      weatherInterval = RETRY_INTERVAL;
    }
  }
}

String makeCityCode(const String& name) {
  String code = "";
  for (int i = 0; i < 3 && i < (int)name.length(); i++) {
    code += (char)toupper((unsigned char)name[i]);
  }
  while (code.length() < 3) code += ' ';
  return code;
}

void loadConfig() {
  if (!LittleFS.exists("/config.json")) return;
  File f = LittleFS.open("/config.json", "r");
  if (!f) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return;

  slideEnabled = doc["slide"] | true;
  unsigned long sec = doc["sec"] | 10;
  if (sec < 5) sec = 5;
  if (sec > 300) sec = 300;
  slideIntervalSec = sec;

  JsonArray arr = doc["cities"].as<JsonArray>();
  cityCount = 0;
  for (JsonVariant v : arr) {
    if (cityCount >= MAX_CITIES) break;
    String name = v.as<String>();
    name.trim();
    if (name.length() > 0 && name.length() <= 40) {
      cities[cityCount].queryName = name;
      cities[cityCount].valid = false;
      cityCount++;
    }
  }
}

void saveConfig() {
  JsonDocument doc;
  doc["slide"] = slideEnabled;
  doc["sec"] = slideIntervalSec;
  JsonArray arr = doc["cities"].to<JsonArray>();
  for (int i = 0; i < cityCount; i++) {
    arr.add(cities[i].queryName);
  }

  File f = LittleFS.open("/config.json", "w");
  if (!f) return;
  serializeJson(doc, f);
  f.close();
}

void handlePortalRedirect() {
  String url = "http://" + WiFi.localIP().toString() + "/";
  server.sendHeader("Location", url, true);
  server.send(302, "text/plain", "");
}

void playBeepLoud() {
  tone(BUZZER_PIN, 2700, 180);
  delay(220);
  tone(BUZZER_PIN, 2700, 220);
  delay(240);
  noTone(BUZZER_PIN);
}

time_t getCityEpoch(int idx) {
  long offset = (idx >= 0 && idx < cityCount) ? cities[idx].utcOffsetSec : 0;
  time_t nowUtc = time(nullptr);
  if (nowUtc >= 1700000000) {
    return nowUtc + (time_t)offset;
  }
  unsigned long elapsedSec = (millis() - baseMillis) / 1000UL;
  return baseUtcEpoch + (time_t)elapsedSec + (time_t)offset;
}

String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&')       out += F("&amp;");
    else if (c == '<')  out += F("&lt;");
    else if (c == '>')  out += F("&gt;");
    else if (c == '"')  out += F("&quot;");
    else if (c == '\'') out += F("&#39;");
    else                out += c;
  }
  return out;
}

void handleRoot() {
  char timeBuf[25] = "0000-00-00 00:00:00";
  char tempBuf[10] = "0.0";
  char humiBuf[10] = "0";
  long cityEpochVal = 0;
  bool curValid = (cityCount > 0 && cities[currentIdx].valid);

  if (curValid) {
    time_t cityEpoch = getCityEpoch(currentIdx);
    cityEpochVal = (long)cityEpoch;
    struct tm tInfo;
    gmtime_r(&cityEpoch, &tInfo);

    snprintf(timeBuf, sizeof(timeBuf), "%04d-%02d-%02d %02d:%02d:%02d",
             tInfo.tm_year + 1900, tInfo.tm_mon + 1, tInfo.tm_mday,
             tInfo.tm_hour, tInfo.tm_min, tInfo.tm_sec);
    dtostrf(cities[currentIdx].temp, 0, 1, tempBuf);
    dtostrf(cities[currentIdx].humi, 0, 0, humiBuf);
  }

  String html;
  html.reserve(4800);
  html += F("<!DOCTYPE html><html lang='ko'><head><meta charset='UTF-8'>");
  html += F("<meta name='viewport' content='width=device-width, initial-scale=1.0'>");
  html += F("<title>ESP8266 World Clock</title>");
  html += F("<style>");
  html += F("body{font-family:-apple-system,sans-serif;background:#f0f4f8;margin:0;padding:16px;display:flex;justify-content:center;}");
  html += F(".card{background:#fff;padding:20px;border-radius:16px;box-shadow:0 4px 12px rgba(0,0,0,0.1);max-width:420px;width:100%;}");
  html += F("h2{margin:0 0 14px;color:#1e293b;font-size:20px;text-align:center;}");
  html += F(".status{background:#f8fafc;border:1px solid #e2e8f0;border-radius:12px;padding:14px;margin-bottom:16px;text-align:center;}");
  html += F(".city{font-size:21px;font-weight:bold;color:#0f172a;margin-bottom:4px;}");
  html += F(".time{font-size:16px;color:#475569;margin-bottom:8px;font-variant-numeric:tabular-nums;}");
  html += F(".weather{font-size:17px;font-weight:600;color:#2563eb;}");
  html += F(".bar{display:flex;align-items:center;justify-content:space-between;gap:6px;background:#f1f5f9;padding:10px 12px;border-radius:10px;margin-bottom:14px;flex-wrap:wrap;}");
  html += F(".btn{text-decoration:none;padding:6px 10px;border-radius:8px;font-size:13px;font-weight:600;display:inline-block;}");
  html += F(".on{background:#16a34a;color:#fff;} .off{background:#64748b;color:#fff;}");
  html += F(".sec{background:#e2e8f0;color:#334155;} .sec.act{background:#2563eb;color:#fff;}");
  html += F(".list{display:flex;flex-direction:column;gap:8px;margin-bottom:16px;}");
  html += F(".item{display:flex;align-items:center;justify-content:space-between;padding:10px 12px;border:1px solid #e2e8f0;border-radius:10px;background:#fff;}");
  html += F(".item.now{border-color:#2563eb;background:#eff6ff;}");
  html += F(".info{font-size:14px;color:#0f172a;} .sub{font-size:12px;color:#64748b;}");
  html += F(".acts{display:flex;gap:6px;}");
  html += F(".show{background:#2563eb;color:#fff;} .del{background:#ef4444;color:#fff;}");
  html += F("form{display:flex;gap:8px;margin-bottom:12px;}");
  html += F("input[type=text]{flex:1;padding:10px;border:1px solid #cbd5e1;border-radius:8px;font-size:15px;}");
  html += F("button{padding:10px 16px;background:#2563eb;color:#fff;border:none;border-radius:8px;font-size:15px;font-weight:bold;cursor:pointer;}");
  html += F(".quick{display:flex;flex-wrap:wrap;gap:6px;justify-content:center;}");
  html += F(".quick a{text-decoration:none;background:#e2e8f0;color:#334155;padding:6px 11px;border-radius:20px;font-size:13px;}");
  html += F("details.help{margin-top:16px;background:#f8fafc;border:1px solid #e2e8f0;border-radius:10px;padding:10px 12px;font-size:13px;color:#334155;}");
  html += F("details.help summary{cursor:pointer;font-weight:bold;color:#1e293b;list-style:none;display:flex;justify-content:space-between;align-items:center;}");
  html += F("details.help summary::after{content:'▼';font-size:11px;color:#64748b;}");
  html += F("details.help[open] summary::after{content:'▲';}");
  html += F("details.help ul{margin:10px 0 0;padding-left:18px;line-height:1.6;}");
  html += F("details.help li{margin-bottom:6px;}");
  html += F("</style></head><body><div class='card'>");
  html += F("<h2>World Clock Slide</h2>");

  // 현재 표시 중인 도시 카드
  html += F("<div class='status'>");
  if (curValid) {
    html += "<div class='city'>" + htmlEscape(cities[currentIdx].foundName) + " (" + htmlEscape(cities[currentIdx].code) + ")</div>";
  } else {
    html += F("<div class='city'>Loading...</div>");
  }
  html += "<div class='time' id='clk'>" + String(timeBuf) + "</div>";
  html += "<div class='weather'>" + String(tempBuf) + "&deg;C &nbsp;|&nbsp; Hum " + String(humiBuf) + "%</div>";
  html += F("</div>");

  // 자동 순환 제어 바
  html += F("<div class='bar'>");
  html += "<a class='btn " + String(slideEnabled ? "on" : "off") + "' href='/slide?toggle=1'>Slide: " + String(slideEnabled ? "ON" : "OFF") + "</a>";
  html += F("<div>");
  const int secOpts[4] = {5, 10, 15, 30};
  for (int i = 0; i < 4; i++) {
    html += "<a class='btn sec" + String((int)slideIntervalSec == secOpts[i] ? " act" : "") +
            "' href='/slide?sec=" + String(secOpts[i]) + "'>" + String(secOpts[i]) + "s</a> ";
  }
  html += F("</div></div>");

  // 등록된 도시 목록
  html += F("<div class='list'>");
  for (int i = 0; i < cityCount; i++) {
    html += "<div class='item" + String(i == currentIdx ? " now" : "") + "'>";
    html += F("<div class='info'><b>");
    html += htmlEscape(cities[i].valid ? cities[i].foundName : cities[i].queryName);
    html += F("</b>");
    if (cities[i].valid) {
      char tB[8], hB[8];
      dtostrf(cities[i].temp, 0, 1, tB);
      dtostrf(cities[i].humi, 0, 0, hB);
      time_t ep = getCityEpoch(i);
      struct tm ti;
      gmtime_r(&ep, &ti);
      char hm[8];
      snprintf(hm, sizeof(hm), "%02d:%02d", ti.tm_hour, ti.tm_min);
      html += "<div class='sub'>" + String(hm) + " &middot; " + String(tB) + "&deg;C &middot; " + String(hB) + "%</div>";
    } else {
      html += F("<div class='sub'>Loading...</div>");
    }
    html += F("</div><div class='acts'>");
    html += "<a class='btn show' href='/select?idx=" + String(i) + "'>Show</a>";
    if (cityCount > 1) {
      html += "<a class='btn del' href='/delete?idx=" + String(i) + "'>Del</a>";
    }
    html += F("</div></div>");
  }
  html += F("</div>");

  // 도시 추가 폼 (최대 5개)
  if (cityCount < MAX_CITIES) {
    html += F("<form action='/add' method='GET'>");
    html += F("<input type='text' name='city' placeholder='Add city (e.g. Paris)' required>");
    html += F("<button type='submit'>Add</button></form>");
    html += F("<div class='quick'>");
    html += F("<a href='/add?city=Seoul'>+ Seoul</a>");
    html += F("<a href='/add?city=Tokyo'>+ Tokyo</a>");
    html += F("<a href='/add?city=London'>+ London</a>");
    html += F("<a href='/add?city=New%20York'>+ New York</a>");
    html += F("<a href='/add?city=Paris'>+ Paris</a>");
    html += F("</div>");
  } else {
    html += F("<div style='text-align:center;font-size:13px;color:#64748b;'>Max 5 cities reached. Delete one to add more.</div>");
  }

  // 접이식 사용법 안내
  html += F("<details class='help'>");
  html += F("<summary>사용법 보기 (Help)</summary>");
  html += F("<ul>");
  html += F("<li><b>현재 화면</b>: 상단 카드에 지금 LCD에 표시 중인 도시의 실시간 시계와 날씨(5분마다 자동 갱신)가 나타납니다.</li>");
  html += F("<li><b>자동 순환(Slide)</b>: <b>Slide ON/OFF</b>로 여러 도시 자동 전환을 켜고 끌 수 있으며, <b>5s~30s</b> 버튼으로 전환 간격을 조절합니다.</li>");
  html += F("<li><b>목록 관리</b>: <b>Show</b>를 누르면 해당 도시가 LCD에 즉시 표시되고, <b>Del</b>로 목록에서 삭제할 수 있습니다. (최소 1개 유지)</li>");
  html += F("<li><b>도시 추가</b>: 영문 도시명(예: <i>Paris, Sydney</i>)을 입력해 <b>Add</b>를 누르거나 빠른 버튼을 누르면 최대 5개까지 등록됩니다.</li>");
  html += F("<li><b>자동 저장</b>: 등록한 도시와 순환 설정은 기기에 자동 저장되어 전원을 껐다 켜도 그대로 유지됩니다.</li>");
  html += F("</ul>");
  html += F("</details>");

  html += F("</div>");

  if (curValid && cityEpochVal > 0) {
    html += F("<script>let e=");
    html += String(cityEpochVal);
    html += F(";const p=n=>String(n).padStart(2,'0');setInterval(()=>{e++;const d=new Date(e*1000);document.getElementById('clk').textContent=`${d.getUTCFullYear()}-${p(d.getUTCMonth()+1)}-${p(d.getUTCDate())} ${p(d.getUTCHours())}:${p(d.getUTCMinutes())}:${p(d.getUTCSeconds())}`;},1000);</script>");
  }

  html += F("</body></html>");
  server.send(200, "text/html", html);
}

void handleAdd() {
  if (server.hasArg("city")) {
    String q = server.arg("city");
    q.trim();
    if (q.length() > 0) {
      for (int i = 0; i < cityCount; i++) {
        if (cities[i].queryName.equalsIgnoreCase(q) || cities[i].foundName.equalsIgnoreCase(q)) {
          currentIdx = i;
          lastSlideMs = millis();
          printLcdNow();
          server.sendHeader("Location", "/");
          server.send(303);
          return;
        }
      }

      if (cityCount >= MAX_CITIES) {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("List Full (Max5)");
        delay(1000);
        printLcdNow();
      } else {
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Adding City...");
        lcd.setCursor(0, 1);
        lcd.print(q.substring(0, 16));

        CityInfo tempCity;
        if (fetchCityFull(q, tempCity)) {
          cities[cityCount] = tempCity;
          currentIdx = cityCount;
          cityCount++;
          saveConfig();
          playBeepLoud();
          lastSlideMs = millis();
          lastLcdTick = millis();
          printLcdNow();
        } else {
          lcd.clear();
          lcd.setCursor(0, 0);
          lcd.print("City Not Found!");
          delay(1200);
          printLcdNow();
        }
      }
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleDelete() {
  if (server.hasArg("idx") && cityCount > 1) {
    int idx = server.arg("idx").toInt();
    if (idx >= 0 && idx < cityCount) {
      for (int i = idx; i < cityCount - 1; i++) {
        cities[i] = cities[i + 1];
      }
      cityCount--;
      if (currentIdx >= cityCount) currentIdx = 0;
      saveConfig();
      lastSlideMs = millis();
      printLcdNow();
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSelect() {
  if (server.hasArg("idx")) {
    int idx = server.arg("idx").toInt();
    if (idx >= 0 && idx < cityCount && cities[idx].valid) {
      currentIdx = idx;
      lastSlideMs = millis();
      lastLcdTick = millis();
      printLcdNow();
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSlide() {
  if (server.hasArg("toggle")) {
    slideEnabled = !slideEnabled;
  }
  if (server.hasArg("sec")) {
    int s = server.arg("sec").toInt();
    if (s >= 5 && s <= 300) {
      slideIntervalSec = (unsigned long)s;
    }
  }
  saveConfig();
  lastSlideMs = millis();
  server.sendHeader("Location", "/");
  server.send(303);
}

String urlEncodeCity(const String& s) {
  String out;
  out.reserve(s.length() * 3);
  const char* hex = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[(c >> 4) & 0x0F];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

bool fetchCityFull(const String& query, CityInfo& out) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  String geoUrl = "http://geocoding-api.open-meteo.com/v1/search?name=" +
                  urlEncodeCity(query) + "&count=1&language=en&format=json";

  if (!http.begin(client, geoUrl)) return false;
  int httpCode = http.GET();
  yield();
  if (httpCode != HTTP_CODE_OK) {
    http.end();
    return false;
  }

  JsonDocument geoFilter;
  geoFilter["results"][0]["name"] = true;
  geoFilter["results"][0]["latitude"] = true;
  geoFilter["results"][0]["longitude"] = true;

  JsonDocument geoDoc;
  DeserializationError geoErr = deserializeJson(
      geoDoc, http.getStream(), DeserializationOption::Filter(geoFilter));
  http.end();

  if (geoErr || geoDoc["results"].size() == 0) {
    return false;
  }

  out.queryName = query;
  out.foundName = geoDoc["results"][0]["name"] | query;
  out.code = makeCityCode(out.foundName);
  out.lat = geoDoc["results"][0]["latitude"] | 0.0;
  out.lon = geoDoc["results"][0]["longitude"] | 0.0;

  return fetchWeatherOnly(out);
}

bool fetchWeatherOnly(CityInfo& c) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  String weatherUrl = "http://api.open-meteo.com/v1/forecast?latitude=" + String(c.lat, 4) +
                      "&longitude=" + String(c.lon, 4) +
                      "&current=temperature_2m,relative_humidity_2m&timezone=auto&timeformat=unixtime";

  if (!http.begin(client, weatherUrl)) return false;
  int httpCode = http.GET();
  yield();
  if (httpCode != HTTP_CODE_OK) {
    http.end();
    return false;
  }

  JsonDocument wFilter;
  wFilter["utc_offset_seconds"] = true;
  wFilter["current"]["time"] = true;
  wFilter["current"]["temperature_2m"] = true;
  wFilter["current"]["relative_humidity_2m"] = true;

  JsonDocument wDoc;
  DeserializationError wErr = deserializeJson(
      wDoc, http.getStream(), DeserializationOption::Filter(wFilter));
  http.end();

  if (wErr) return false;

  long currentUtcEpoch = wDoc["current"]["time"] | 0;
  if (currentUtcEpoch <= 0) return false;

  c.utcOffsetSec = wDoc["utc_offset_seconds"] | 0;
  c.temp = wDoc["current"]["temperature_2m"] | 0.0f;
  c.humi = wDoc["current"]["relative_humidity_2m"] | 0.0f;
  c.valid = true;

  baseUtcEpoch = (time_t)currentUtcEpoch;
  baseMillis = millis();
  return true;
}

bool refreshAllCities() {
  int okCount = 0;
  for (int i = 0; i < cityCount; i++) {
    server.handleClient();
    yield();
    bool ok = cities[i].valid
                  ? fetchWeatherOnly(cities[i])
                  : fetchCityFull(cities[i].queryName, cities[i]);
    if (ok) okCount++;
  }
  return okCount > 0;
}

void printLcdNow() {
  if (cityCount == 0 || !cities[currentIdx].valid) return;

  CityInfo& c = cities[currentIdx];
  time_t cityEpoch = getCityEpoch(currentIdx);
  struct tm tInfo;
  gmtime_r(&cityEpoch, &tInfo);

  char tStr[8], hStr[8];
  dtostrf(c.temp, 0, 1, tStr);
  dtostrf(c.humi, 0, 0, hStr);

  char tmp0[17], tmp1[17], line0[17], line1[17];

  snprintf(tmp0, sizeof(tmp0), "%s %02d/%02d %02d:%02d",
           c.code.c_str(),
           tInfo.tm_mon + 1,
           tInfo.tm_mday,
           tInfo.tm_hour,
           tInfo.tm_min);
  snprintf(line0, sizeof(line0), "%-16s", tmp0);

  snprintf(tmp1, sizeof(tmp1), "T:%sC H:%s%%", tStr, hStr);

  if (cityCount > 1 && strlen(tmp1) <= 12) {
    char idxStr[5];
    snprintf(idxStr, sizeof(idxStr), "%d/%d", currentIdx + 1, cityCount);
    snprintf(line1, sizeof(line1), "%-13s%3s", tmp1, idxStr);
  } else {
    snprintf(line1, sizeof(line1), "%-16s", tmp1);
  }

  lcd.setCursor(0, 0);
  lcd.print(line0);
  lcd.setCursor(0, 1);
  lcd.print(line1);
}
