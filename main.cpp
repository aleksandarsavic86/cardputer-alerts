// Cardputer Hazard Alerts v0.2
// WiFi setup -> region setup -> GPS -> one screen per agency/hazard.
//
// Keys:  , (left)  / (right)  ; (up)  . (down)   GO button = next screen
//        0 = overview, 1-9 = jump to screen
//        Enter = open item   a = acknowledge item   x = acknowledge all on screen
//        m = mute beep       u = refresh all        w = WiFi setup   c = region setup

#include <M5Cardputer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <TinyGPSPlus.h>
#include <Preferences.h>
#include <vector>
#include <algorithm>
#include <time.h>

// ---------- Hardware: GPS pins (CHECK for your setup) ----------
// Default = Grove port (G1 = RX from GPS, G2 = TX to GPS). The Cardputer-Adv
// Cap LoRa-1262 GPS uses different pins: check M5's pin table and change these.
#define GPS_RX 1
#define GPS_TX 2
#define GPS_BAUD 9600

#define UA "CardputerAlerts/0.2 (you@example.com)"   // NWS asks for a contact in the UA

// ---------- Config ----------
struct Config {
  String ssid, pass;
  String county;          // optional NWS county/zone code e.g. TXC201 (blank = use GPS point)
  int radiusKm = 100;
  bool hasManual = false;
  double mlat = 0, mlon = 0;
  bool configured = false;
} cfg;
Preferences prefs;

void loadCfg() {
  prefs.begin("alerts", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.county = prefs.getString("county", "");
  cfg.radiusKm = prefs.getInt("radius", 100);
  cfg.hasManual = prefs.getBool("hasman", false);
  cfg.mlat = prefs.getDouble("mlat", 0);
  cfg.mlon = prefs.getDouble("mlon", 0);
  cfg.configured = prefs.getBool("cfgd", false);
  prefs.end();
}
void saveCfg() {
  prefs.begin("alerts", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("county", cfg.county);
  prefs.putInt("radius", cfg.radiusKm);
  prefs.putBool("hasman", cfg.hasManual);
  prefs.putDouble("mlat", cfg.mlat);
  prefs.putDouble("mlon", cfg.mlon);
  prefs.putBool("cfgd", cfg.configured);
  prefs.end();
}

// ---------- Utilities ----------
uint32_t hashStr(const String& s) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < s.length(); i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
  return h;
}
double distKm(double la1, double lo1, double la2, double lo2) {
  const double R = 6371.0;
  double dLa = (la2 - la1) * DEG_TO_RAD, dLo = (lo2 - lo1) * DEG_TO_RAD;
  double a = sin(dLa / 2) * sin(dLa / 2) + cos(la1 * DEG_TO_RAD) * cos(la2 * DEG_TO_RAD) * sin(dLo / 2) * sin(dLo / 2);
  return 2 * R * asin(sqrt(a));
}
String clip(const String& s, int n) { return s.length() <= (unsigned)n ? s : s.substring(0, n - 1) + "~"; }
String isoDaysAgo(int days) {
  time_t now = time(nullptr);
  if (now < 1700000000) return "";   // clock not synced yet
  time_t from = now - 86400L * days; struct tm t; gmtime_r(&from, &t);
  char buf[24]; strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &t);
  return String(buf);
}
int scaleVal(JsonVariant v) {   // NOAA gives scales as strings or numbers
  if (v.is<int>()) return v.as<int>();
  const char* s = v.as<const char*>();
  return s ? String(s).toInt() : 0;
}

// ---------- Data model ----------
struct Item { String title, detail; uint8_t sev; uint32_t id; };   // sev 0 info .. 3 extreme
typedef bool (*FetchFn)(std::vector<Item>&);
struct Source {
  const char* name; const char* shortName; uint16_t color; uint32_t interval; FetchFn fetch;
  std::vector<Item> items; bool ok = false, primed = false; uint32_t last = 0;
  Source(const char* n, const char* sn, uint16_t c, uint32_t iv, FetchFn f)
    : name(n), shortName(sn), color(c), interval(iv), fetch(f) {}
};

void addItem(std::vector<Item>& v, const char* src, const String& title, const String& detail, uint8_t sev, const String& key) {
  v.push_back({title, detail, sev, hashStr(String(src) + key)});
}

std::vector<uint32_t> acked, seen;
bool has(const std::vector<uint32_t>& v, uint32_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }
void loadAcks() {
  prefs.begin("alerts", true);
  size_t n = prefs.getBytesLength("acks");
  if (n >= 4) { acked.resize(n / 4); prefs.getBytes("acks", acked.data(), (n / 4) * 4); }
  prefs.end();
}
void saveAcks() {
  if (acked.size() > 100) acked.erase(acked.begin(), acked.begin() + (acked.size() - 100));
  prefs.begin("alerts", false);
  if (acked.empty()) prefs.remove("acks"); else prefs.putBytes("acks", acked.data(), acked.size() * 4);
  prefs.end();
}

// ---------- Location ----------
TinyGPSPlus gps;
struct Loc { bool valid = false; double lat = 0, lon = 0; String how = "none"; } loc;
struct Geo { bool valid = false; String state, fips, county; double lat = 0, lon = 0; } geo;
double ipLat = 0, ipLon = 0; bool ipOk = false;

// ---------- HTTP ----------
bool httpJson(const String& url, JsonDocument& doc, JsonDocument& filter) {
  bool https = url.startsWith("https");
  WiFiClientSecure sc; WiFiClient pc; HTTPClient http;
  if (https) { sc.setInsecure(); if (!http.begin(sc, url)) return false; }   // TODO: pin certificates
  else if (!http.begin(pc, url)) return false;
  http.setUserAgent(UA);
  http.addHeader("Accept", "application/json");
  http.setTimeout(15000);
  http.useHTTP10(true);   // avoid chunked encoding with the stream parser
  int code = http.GET();
  if (code != 200) { http.end(); return false; }
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  return !e;
}

void fetchIpLocation() {
  if (ipOk || WiFi.status() != WL_CONNECTED) return;
  WiFiClient c; HTTPClient http;
  if (!http.begin(c, "http://ip-api.com/json/?fields=lat,lon")) return;
  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) { ipLat = doc["lat"]; ipLon = doc["lon"]; ipOk = true; }
  }
  http.end();
}

void updateLocation() {
  if (gps.location.isValid() && gps.location.age() < 600000) {
    loc.valid = true; loc.lat = gps.location.lat(); loc.lon = gps.location.lng(); loc.how = "GPS";
  } else if (cfg.hasManual) {
    loc.valid = true; loc.lat = cfg.mlat; loc.lon = cfg.mlon; loc.how = "manual";
  } else {
    fetchIpLocation();
    if (ipOk) { loc.valid = true; loc.lat = ipLat; loc.lon = ipLon; loc.how = "IP~"; }
  }
}

// Reverse-geocode lat/lon -> state + county (FCC Census block API, no key).
void fetchGeo() {
  String url = "https://geo.fcc.gov/api/census/block/find?format=json&latitude=" + String(loc.lat, 5) + "&longitude=" + String(loc.lon, 5);
  JsonDocument filter, doc;
  filter["County"]["FIPS"] = true; filter["County"]["name"] = true; filter["State"]["code"] = true;
  if (!httpJson(url, doc, filter)) return;
  geo.state = String(doc["State"]["code"] | "");
  geo.fips = String(doc["County"]["FIPS"] | "");
  geo.county = String(doc["County"]["name"] | "");
  geo.lat = loc.lat; geo.lon = loc.lon;
  geo.valid = geo.state.length() > 0;
}

// ---------- Fetchers ----------
// NWS-format alerts (also used for tsunami events)
bool fetchNWSCommon(const String& qs, bool tsunami, const char* nm, std::vector<Item>& out) {
  JsonDocument filter, doc;
  filter["features"][0]["id"] = true;
  filter["features"][0]["properties"]["event"] = true;
  filter["features"][0]["properties"]["severity"] = true;
  filter["features"][0]["properties"]["headline"] = true;
  filter["features"][0]["properties"]["areaDesc"] = true;
  if (!httpJson("https://api.weather.gov/alerts/active?" + qs, doc, filter)) return false;
  for (JsonObject f : doc["features"].as<JsonArray>()) {
    JsonObject p = f["properties"];
    String ev = p["event"] | "Alert", head = p["headline"] | "", area = p["areaDesc"] | "";
    String id = f["id"] | ""; if (!id.length()) id = head;
    uint8_t sev;
    if (tsunami) sev = ev.indexOf("Warning") >= 0 ? 3 : ev.indexOf("Watch") >= 0 ? 2 : 1;
    else {
      String sv = p["severity"] | "";
      sev = sv == "Extreme" ? 3 : sv == "Severe" ? 2 : sv == "Moderate" ? 1 : 0;
    }
    addItem(out, nm, ev, head + "\n" + area, sev, id);
  }
  return true;
}
bool fetchNWS(std::vector<Item>& out) {
  String qs = cfg.county.length() ? "zone=" + cfg.county : "point=" + String(loc.lat, 4) + "," + String(loc.lon, 4);
  return fetchNWSCommon(qs, false, "nws", out);
}
bool fetchTsunami(std::vector<Item>& out) {
  return fetchNWSCommon("event=Tsunami%20Warning,Tsunami%20Watch,Tsunami%20Advisory", true, "tsu", out);
}

bool fetchQuakesCommon(bool local, std::vector<Item>& out) {
  String url = "https://earthquake.usgs.gov/fdsnws/event/1/query?format=geojson&orderby=time&limit=15";
  if (local) url += "&minmagnitude=2.5&latitude=" + String(loc.lat, 4) + "&longitude=" + String(loc.lon, 4) + "&maxradiuskm=" + String(cfg.radiusKm);
  else url += "&minmagnitude=5";
  String from = isoDaysAgo(2);
  if (from.length()) url += "&starttime=" + from;
  JsonDocument filter, doc;
  filter["features"][0]["id"] = true;
  filter["features"][0]["properties"]["mag"] = true;
  filter["features"][0]["properties"]["place"] = true;
  filter["features"][0]["properties"]["time"] = true;
  filter["features"][0]["geometry"]["coordinates"] = true;
  if (!httpJson(url, doc, filter)) return false;
  time_t now = time(nullptr);
  for (JsonObject f : doc["features"].as<JsonArray>()) {
    JsonObject p = f["properties"];
    float mag = p["mag"] | 0.0f;
    uint8_t sev = local ? (mag >= 5 ? 3 : mag >= 4 ? 2 : mag >= 3 ? 1 : 0)
                        : (mag >= 7 ? 3 : mag >= 6 ? 2 : 1);
    int64_t tms = p["time"] | (int64_t)0;
    String age = (now > 1700000000 && tms) ? String((int)((now - tms / 1000) / 3600)) + "h ago" : "";
    String detail = String(p["place"] | "?");
    JsonArray c = f["geometry"]["coordinates"];
    if (local && c.size() >= 2) detail += "  " + String((int)distKm(loc.lat, loc.lon, c[1].as<double>(), c[0].as<double>())) + " km away";
    addItem(out, local ? "eq" : "eqw", "M" + String(mag, 1) + " " + age, detail, sev, String(f["id"] | detail.c_str()));
  }
  return true;
}
bool fetchQuakes(std::vector<Item>& out) { return fetchQuakesCommon(true, out); }
bool fetchQuakesWorld(std::vector<Item>& out) { return fetchQuakesCommon(false, out); }

// NHC active tropical cyclones (Atlantic + East/Central Pacific)
bool fetchHurricanes(std::vector<Item>& out) {
  JsonDocument filter, doc;
  JsonObject f = filter["activeStorms"][0].to<JsonObject>();
  f["id"] = true; f["name"] = true; f["classification"] = true; f["intensity"] = true;
  f["latitudeNumeric"] = true; f["longitudeNumeric"] = true; f["movementDir"] = true; f["movementSpeed"] = true;
  if (!httpJson("https://www.nhc.noaa.gov/CurrentStorms.json", doc, filter)) return false;
  for (JsonObject s : doc["activeStorms"].as<JsonArray>()) {
    String cls = s["classification"] | "";
    int kt = scaleVal(s["intensity"]);
    double la = s["latitudeNumeric"] | 0.0, lo = s["longitudeNumeric"] | 0.0;
    int d = (int)distKm(loc.lat, loc.lon, la, lo);
    uint8_t sev = cls == "HU" ? (kt >= 96 ? 3 : 2) : cls == "TS" ? 2 : 1;
    if (d > 1500 && sev > 1) sev = 1;   // far away: informational
    String name = s["name"] | "?";
    addItem(out, "tc", cls + " " + name + " " + String(kt) + "kt",
            String(d) + " km away  moving " + String(s["movementDir"] | 0) + "deg @ " + String(s["movementSpeed"] | 0) + " mph",
            sev, String(s["id"] | name.c_str()));
  }
  return true;
}

// NOAA SWPC space weather scales (R radio blackout, S solar radiation, G geomagnetic)
bool fetchSpace(std::vector<Item>& out) {
  JsonDocument filter, doc;
  for (const char* k : {"R", "S", "G"}) { filter["0"][k]["Scale"] = true; filter["0"][k]["Text"] = true; }
  if (!httpJson("https://services.swpc.noaa.gov/products/noaa-scales.json", doc, filter)) return false;
  struct { const char* k; const char* name; } kinds[] = {{"G", "Geomagnetic storm"}, {"S", "Solar radiation storm"}, {"R", "Radio blackout"}};
  for (auto& kd : kinds) {
    int sc = scaleVal(doc["0"][kd.k]["Scale"]);
    if (sc <= 0) continue;
    uint8_t sev = sc >= 4 ? 3 : sc == 3 ? 2 : 1;
    addItem(out, "spc", String(kd.k) + String(sc) + " " + kd.name, String(doc["0"][kd.k]["Text"] | ""), sev, String(kd.k) + String(sc));
  }
  return true;
}

// USGS Volcano Hazards Program: elevated volcanoes (experimental: field names unverified)
bool fetchVolcano(std::vector<Item>& out) {
  JsonDocument filter, doc;
  JsonObject f = filter[0].to<JsonObject>();
  f["volcano_name"] = true; f["alert_level"] = true; f["color_code"] = true; f["latitude"] = true; f["longitude"] = true;
  if (!httpJson("https://volcanoes.usgs.gov/hans-public/api/volcano/getElevatedVolcanoes", doc, filter)) return false;
  for (JsonObject v : doc.as<JsonArray>()) {
    String lvl = v["alert_level"] | "", name = v["volcano_name"] | "?";
    uint8_t sev = lvl == "WARNING" ? 3 : lvl == "WATCH" ? 2 : lvl == "ADVISORY" ? 1 : 0;
    String detail = String(v["color_code"] | "");
    if (!v["latitude"].isNull() && !v["longitude"].isNull()) {
      int d = (int)distKm(loc.lat, loc.lon, v["latitude"].as<double>(), v["longitude"].as<double>());
      detail += "  " + String(d) + " km away";
      if (d > 1000 && sev > 1) sev = 1;
    }
    addItem(out, "volc", name + " " + lvl, detail, sev, name + lvl);
  }
  return true;
}

// Air quality via Open-Meteo (no key)
bool fetchAir(std::vector<Item>& out) {
  JsonDocument filter, doc;
  filter["current"]["us_aqi"] = true; filter["current"]["pm2_5"] = true; filter["current"]["ozone"] = true;
  String url = "https://air-quality-api.open-meteo.com/v1/air-quality?current=us_aqi,pm2_5,ozone&latitude=" + String(loc.lat, 3) + "&longitude=" + String(loc.lon, 3);
  if (!httpJson(url, doc, filter)) return false;
  int aqi = doc["current"]["us_aqi"] | -1;
  if (aqi < 0) return true;
  uint8_t sev = aqi >= 201 ? 3 : aqi >= 151 ? 2 : aqi >= 101 ? 1 : 0;
  const char* cat = aqi >= 301 ? "Hazardous" : aqi >= 201 ? "Very unhealthy" : aqi >= 151 ? "Unhealthy" : aqi >= 101 ? "Unhealthy (sensitive)" : aqi >= 51 ? "Moderate" : "Good";
  addItem(out, "aqi", "AQI " + String(aqi) + " " + cat,
          "PM2.5 " + String((float)(doc["current"]["pm2_5"] | 0.0f), 1) + "  O3 " + String((float)(doc["current"]["ozone"] | 0.0f), 0),
          sev, String(cat));
  return true;
}

// Radiation: Safecast crowd-sourced readings (sparse; EPA RadNet would be the official source to add)
bool fetchRadiation(std::vector<Item>& out) {
  String url = "https://api.safecast.org/measurements.json?per_page=15&distance=" + String(cfg.radiusKm * 1000) +
               "&latitude=" + String(loc.lat, 4) + "&longitude=" + String(loc.lon, 4);
  JsonDocument filter, doc;
  filter[0]["value"] = true; filter[0]["unit"] = true; filter[0]["captured_at"] = true;
  if (!httpJson(url, doc, filter)) return false;
  for (JsonObject m : doc.as<JsonArray>()) {
    float v = m["value"] | 0.0f; String unit = m["unit"] | "", at = m["captured_at"] | "";
    uint8_t sev = 0;
    if (unit == "cpm") sev = v >= 1000 ? 3 : v >= 500 ? 2 : v >= 150 ? 1 : 0;  // ~334 cpm = 1 uSv/h on LND7317
    addItem(out, "rad", String(v, 0) + " " + unit, at, sev, at + String(v));
  }
  return true;
}

// NASA EONET open natural events (wildfires, volcanoes, severe storms, floods...) in a box around you
bool fetchEonet(std::vector<Item>& out) {
  double dLat = cfg.radiusKm / 111.0, dLon = cfg.radiusKm / (111.0 * max(0.2, cos(loc.lat * DEG_TO_RAD)));
  String url = "https://eonet.gsfc.nasa.gov/api/v3/events?status=open&limit=20&bbox=" +   // minLon,maxLat,maxLon,minLat
               String(loc.lon - dLon, 3) + "," + String(loc.lat + dLat, 3) + "," + String(loc.lon + dLon, 3) + "," + String(loc.lat - dLat, 3);
  JsonDocument filter, doc;
  filter["events"][0]["id"] = true; filter["events"][0]["title"] = true; filter["events"][0]["categories"][0]["title"] = true;
  if (!httpJson(url, doc, filter)) return false;
  for (JsonObject e : doc["events"].as<JsonArray>()) {
    String cat = e["categories"][0]["title"] | "Event";
    uint8_t sev = (cat == "Wildfires" || cat == "Volcanoes" || cat == "Severe Storms") ? 2 : 1;
    addItem(out, "eonet", cat, String(e["title"] | "?"), sev, String(e["id"] | ""));
  }
  return true;
}

// FEMA disaster declarations for your state; items for your county or statewide get priority
bool fetchFema(std::vector<Item>& out) {
  String st = geo.valid ? geo.state : cfg.county.substring(0, 2);
  if (st.length() != 2) return false;
  String flt = "state%20eq%20%27" + st + "%27";
  String from = isoDaysAgo(120);
  if (from.length()) flt += "%20and%20declarationDate%20ge%20%27" + from + ".000Z%27";
  String url = "https://www.fema.gov/api/open/v2/DisasterDeclarationsSummaries?%24top=40&%24orderby=declarationDate%20desc"
               "&%24select=disasterNumber,declarationTitle,incidentType,declarationDate,designatedArea,fipsCountyCode,incidentEndDate"
               "&%24filter=" + flt;
  JsonDocument filter, doc;
  JsonObject f = filter["DisasterDeclarationsSummaries"][0].to<JsonObject>();
  for (const char* k : {"disasterNumber", "declarationTitle", "incidentType", "declarationDate", "designatedArea", "fipsCountyCode", "incidentEndDate"}) f[k] = true;
  if (!httpJson(url, doc, filter)) return false;
  String myCounty = geo.valid && geo.fips.length() >= 5 ? geo.fips.substring(2) : "";
  for (JsonObject d : doc["DisasterDeclarationsSummaries"].as<JsonArray>()) {
    String area = d["designatedArea"] | "", code = d["fipsCountyCode"] | "";
    bool mine = !myCounty.length() || code == myCounty || area.indexOf("Statewide") >= 0;
    if (!mine) continue;
    bool ongoing = d["incidentEndDate"].isNull() || String(d["incidentEndDate"] | "").length() == 0;
    String date = String(d["declarationDate"] | ""); date = date.substring(0, 10);
    addItem(out, "fema", String(d["incidentType"] | "Disaster") + " DR-" + String(d["disasterNumber"] | 0),
            String(d["declarationTitle"] | "") + "\n" + area + " (" + date + ")", ongoing ? 2 : 1,
            String(d["disasterNumber"] | 0) + area);
  }
  return true;
}

// ---------- Source table ----------
enum { SRC_NWS, SRC_TSU, SRC_EQ, SRC_EQW, SRC_TC, SRC_SPACE, SRC_VOLC, SRC_AQI, SRC_RAD, SRC_EONET, SRC_FEMA, NSRC };
const int NSCREENS = NSRC + 2;   // overview + sources + settings
#define MIN(n) ((n) * 60UL * 1000UL)
Source sources[NSRC] = {
  Source("NOAA / NWS Alerts",  "NWS",       TFT_CYAN,       MIN(2),  fetchNWS),
  Source("Tsunami (NWS)",      "Tsunami",   TFT_BLUE,       MIN(3),  fetchTsunami),
  Source("USGS Quakes (local)","Quakes",    TFT_ORANGE,     MIN(5),  fetchQuakes),
  Source("USGS Quakes (world M5+)","World EQ", 0xFBE0,       MIN(10), fetchQuakesWorld),
  Source("NHC Tropical Cyclones","Hurricane", TFT_RED,      MIN(10), fetchHurricanes),
  Source("NOAA Space Weather", "SpaceWx",   TFT_PURPLE,     MIN(10), fetchSpace),
  Source("USGS Volcanoes",     "Volcano",   0xFC00,         MIN(30), fetchVolcano),
  Source("Air Quality",        "Air Qual",  TFT_YELLOW,     MIN(15), fetchAir),
  Source("Radiation (Safecast)","Radiation",TFT_GREEN,      MIN(15), fetchRadiation),
  Source("NASA EONET Events",  "EONET",     TFT_MAGENTA,    MIN(15), fetchEonet),
  Source("FEMA Declarations",  "FEMA",      TFT_LIGHTGREY,  MIN(30), fetchFema),
};

// ---------- UI state ----------
int screenIdx = 0, cursor = 0;
bool showDetail = false, dirty = true, muted = false;

uint16_t sevColor(uint8_t s) {
  switch (s) { case 3: return TFT_RED; case 2: return TFT_ORANGE; case 1: return TFT_YELLOW; default: return TFT_WHITE; }
}
void beep(int n = 2) {
  if (muted) return;
  for (int i = 0; i < n; i++) { M5Cardputer.Speaker.tone(2200, 150); delay(220); }
}
void msg(const String& l1, const String& l2 = "") {
  auto& d = M5Cardputer.Display;
  d.fillScreen(TFT_BLACK); d.setTextColor(TFT_WHITE, TFT_BLACK); d.setTextSize(1);
  d.setCursor(6, 40); d.print(l1);
  d.setCursor(6, 56); d.print(l2);
}

// Blocking text input. Enter confirms, Del erases.
String promptInput(const String& label, String val, bool mask = false, const String& hint = "") {
  auto& d = M5Cardputer.Display;
  bool redraw = true;
  while (true) {
    M5Cardputer.update();
    if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
      auto st = M5Cardputer.Keyboard.keysState();
      for (char c : st.word) val += c;
      if (st.del && val.length()) val.remove(val.length() - 1);
      if (st.enter) return val;
      redraw = true;
    }
    if (redraw) {
      d.fillScreen(TFT_BLACK); d.setTextSize(1); d.setTextColor(TFT_CYAN, TFT_BLACK);
      d.setCursor(6, 8); d.print(label);
      d.setTextColor(TFT_DARKGREY, TFT_BLACK); d.setCursor(6, 22); d.print(hint);
      d.setTextColor(TFT_WHITE, TFT_BLACK); d.setTextSize(2);
      String shown = mask ? String(std::string(val.length(), '*').c_str()) : val;
      d.setCursor(6, 60); d.print(clip(shown + "_", 19));
      d.setTextSize(1); d.setTextColor(TFT_DARKGREY, TFT_BLACK);
      d.setCursor(6, 120); d.print("Enter = OK   Del = erase");
      redraw = false;
    }
    delay(10);
  }
}

// Pick from a list with ; (up) . (down) Enter/GO (select)
int pickFromList(const String& title, const std::vector<String>& opts) {
  auto& d = M5Cardputer.Display;
  int cur = 0; bool redraw = true;
  while (true) {
    M5Cardputer.update();
    if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
      auto st = M5Cardputer.Keyboard.keysState();
      for (char c : st.word) {
        if (c == ';' && cur > 0) cur--;
        if (c == '.' && cur < (int)opts.size() - 1) cur++;
      }
      if (st.enter) return cur;
      redraw = true;
    }
    if (M5Cardputer.BtnA.wasPressed()) return cur;
    if (redraw) {
      d.fillScreen(TFT_BLACK); d.setTextSize(1);
      d.setTextColor(TFT_CYAN, TFT_BLACK); d.setCursor(4, 3); d.print(title);
      int first = max(0, cur - 8);
      for (int i = first; i < (int)opts.size() && i < first + 9; i++) {
        d.setTextColor(i == cur ? TFT_BLACK : TFT_WHITE, i == cur ? TFT_WHITE : TFT_BLACK);
        d.setCursor(4, 16 + (i - first) * 12); d.print(clip(opts[i], 38));
      }
      redraw = false;
    }
    delay(10);
  }
}

// ---------- WiFi + region setup ----------
bool connectWifi() {
  msg("Connecting to", cfg.ssid);
  WiFi.mode(WIFI_STA);
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(200);
  if (WiFi.status() == WL_CONNECTED) { configTime(0, 0, "pool.ntp.org", "time.nist.gov"); return true; }
  return false;
}
void wifiSetup() {
  while (true) {
    msg("Scanning WiFi...");
    WiFi.mode(WIFI_STA); WiFi.disconnect();
    int n = WiFi.scanNetworks();
    std::vector<String> names;
    for (int i = 0; i < n; i++) names.push_back(WiFi.SSID(i) + " (" + String(WiFi.RSSI(i)) + ")");
    names.push_back("[ type SSID manually ]");
    names.push_back("[ rescan ]");
    int sel = pickFromList("Select WiFi network", names);
    if (sel == (int)names.size() - 1) continue;
    if (sel == (int)names.size() - 2) cfg.ssid = promptInput("WiFi SSID", "");
    else cfg.ssid = WiFi.SSID(sel);
    cfg.pass = promptInput("WiFi password", "", false, cfg.ssid);
    if (connectWifi()) { saveCfg(); return; }
    msg("Connection failed", "Try again...");
    delay(1500);
  }
}
void regionSetup() {
  String r = promptInput("Radius (km)", String(cfg.radiusKm), false, "Quakes / radiation / events / air");
  cfg.radiusKm = constrain(r.toInt() > 0 ? r.toInt() : 100, 5, 1000);
  cfg.county = promptInput("NWS county code", cfg.county, false, "e.g. TXC201 (blank = auto from GPS)");
  cfg.county.trim(); cfg.county.toUpperCase();
  String la = promptInput("Manual latitude", cfg.hasManual ? String(cfg.mlat, 4) : "", false, "Blank = use GPS");
  la.trim();
  if (la.length()) {
    String lo = promptInput("Manual longitude", cfg.hasManual ? String(cfg.mlon, 4) : "", false, "e.g. -95.3698");
    cfg.mlat = la.toDouble(); cfg.mlon = lo.toDouble(); cfg.hasManual = true;
  } else cfg.hasManual = false;
  cfg.configured = true;
  saveCfg();
  geo.valid = false;                                   // re-resolve county
  for (auto& s : sources) s.last = 0;                  // refetch everything
}

// ---------- Fetch scheduling (one source per loop pass keeps the UI responsive) ----------
void runSource(int i) {
  auto& s = sources[i];
  auto& d = M5Cardputer.Display;
  d.fillRect(0, 124, 240, 11, TFT_BLACK); d.setTextColor(TFT_YELLOW, TFT_BLACK);
  d.setCursor(4, 125); d.print("Updating " + String(s.shortName) + "...");
  std::vector<Item> out;
  bool ok = s.fetch(out);
  s.ok = ok;
  if (ok) {
    std::stable_sort(out.begin(), out.end(), [](const Item& a, const Item& b) { return a.sev > b.sev; });
    s.items = std::move(out);
    bool newHigh = false;
    for (auto& it : s.items) {
      if (it.sev >= 2 && !has(acked, it.id) && !has(seen, it.id)) newHigh = true;
      if (!has(seen, it.id)) seen.push_back(it.id);
    }
    if (seen.size() > 400) seen.erase(seen.begin(), seen.begin() + 200);
    if (newHigh && s.primed) beep(3);
    s.primed = true;
  }
  uint32_t m = millis(); s.last = m ? m : 1;
  dirty = true;
}
void serviceFetch() {
  static uint32_t lastLoc = 0, lastGeoTry = 0, lastWifiTry = 0;
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiTry > 20000) { lastWifiTry = millis(); WiFi.reconnect(); }
    return;
  }
  if (millis() - lastLoc > 5000 || !loc.valid) { lastLoc = millis(); bool was = loc.valid; updateLocation(); if (loc.valid != was) dirty = true; }
  if (!loc.valid) return;
  if ((!geo.valid || distKm(geo.lat, geo.lon, loc.lat, loc.lon) > 10) && millis() - lastGeoTry > 60000) {
    lastGeoTry = millis(); fetchGeo(); dirty = true;
  }
  int pick = -1; uint32_t oldest = UINT32_MAX;
  for (int i = 0; i < NSRC; i++) {
    auto& s = sources[i];
    bool due = s.last == 0 || millis() - s.last >= (s.ok ? s.interval : min<uint32_t>(s.interval, 60000));
    if (due && s.last < oldest) { oldest = s.last; pick = i; }
  }
  if (pick >= 0) runSource(pick);
}

// ---------- Drawing ----------
void header(const String& title, uint16_t col) {
  auto& d = M5Cardputer.Display;
  d.fillRect(0, 0, 240, 14, col);
  d.setTextColor(TFT_BLACK, col); d.setTextSize(1);
  d.setCursor(4, 3); d.print(clip(title, 30));
  String pg = String(muted ? "M " : "") + String(screenIdx + 1) + "/" + String(NSCREENS);
  d.setCursor(240 - 6 * pg.length() - 4, 3); d.print(pg);
}
void footer(const String& t) {
  auto& d = M5Cardputer.Display;
  d.setTextColor(TFT_DARKGREY, TFT_BLACK); d.setCursor(4, 125); d.print(t);
}

uint8_t maxUnackedSev(const Source& s) {
  uint8_t mx = 0; for (auto& it : s.items) if (!has(acked, it.id)) mx = max(mx, it.sev);
  return mx;
}

void drawOverview() {
  auto& d = M5Cardputer.Display;
  header("HAZARD ALERTS", TFT_WHITE);
  for (int i = 0; i < NSRC; i++) {
    auto& s = sources[i];
    int x = 4 + (i % 2) * 120, y = 19 + (i / 2) * 17;
    uint16_t c = !s.ok ? TFT_DARKGREY : (maxUnackedSev(s) == 0 ? TFT_GREEN : sevColor(maxUnackedSev(s)));
    d.fillRect(x, y, 10, 10, c);
    d.setTextColor(s.color, TFT_BLACK); d.setCursor(x + 14, y + 1); d.print(s.shortName);
    int n = 0; for (auto& it : s.items) if (it.sev > 0 && !has(acked, it.id)) n++;
    d.setTextColor(TFT_WHITE, TFT_BLACK); d.setCursor(x + 82, y + 1);
    if (!s.ok) d.print("--"); else if (n) d.print(n); else d.print("ok");
  }
  d.setTextColor(TFT_DARKGREY, TFT_BLACK); d.setCursor(4, 125);
  if (loc.valid) d.printf("%.2f,%.2f %s %s", loc.lat, loc.lon, loc.how.c_str(), geo.valid ? (geo.state + " " + geo.county).c_str() : "");
  else d.print("Waiting for location...");
}

void drawSource(int i) {
  auto& d = M5Cardputer.Display;
  auto& s = sources[i];
  header(String(s.name) + (s.ok ? "" : " (offline)"), s.color);
  if (cursor >= (int)s.items.size()) cursor = max(0, (int)s.items.size() - 1);
  if (showDetail && cursor < (int)s.items.size()) {
    d.setTextWrap(true); d.setTextColor(sevColor(s.items[cursor].sev), TFT_BLACK);
    d.setCursor(4, 20); d.println(s.items[cursor].title);
    d.setTextColor(TFT_WHITE, TFT_BLACK); d.println(); d.print(s.items[cursor].detail);
    footer("any key = back");
    return;
  }
  if (s.items.empty()) {
    d.setTextColor(s.ok ? TFT_GREEN : TFT_RED, TFT_BLACK); d.setCursor(4, 40);
    d.print(s.ok ? "All clear in your area." : (s.last ? "Could not fetch data." : "Waiting for first update..."));
  }
  int rows = 5, first = max(0, cursor - rows + 1);
  for (int r = 0; r < rows && first + r < (int)s.items.size(); r++) {
    int idx = first + r; auto& it = s.items[idx];
    bool ack = has(acked, it.id);
    uint16_t bg = idx == cursor ? 0x2104 : TFT_BLACK;
    int y = 17 + r * 21;
    d.fillRect(0, y - 1, 240, 21, bg);
    d.fillRect(2, y + 2, 4, 14, ack ? TFT_DARKGREY : sevColor(it.sev));
    d.setTextColor(ack ? TFT_DARKGREY : sevColor(it.sev), bg);
    d.setCursor(10, y); d.print(clip(String(ack ? "* " : "") + it.title, 37));
    String det = it.detail; int nl = det.indexOf('\n'); if (nl >= 0) det = det.substring(0, nl);
    d.setTextColor(ack ? TFT_DARKGREY : TFT_LIGHTGREY, bg);
    d.setCursor(10, y + 10); d.print(clip(det, 37));
  }
  footer("; . scroll  Enter open  a ack  x all");
}

void drawSettings() {
  auto& d = M5Cardputer.Display;
  header("SETTINGS", TFT_LIGHTGREY);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setCursor(4, 20); d.printf("WiFi: %s  %s", clip(cfg.ssid, 14).c_str(), WiFi.localIP().toString().c_str());
  d.setCursor(4, 32); d.printf("Radius: %d km   Mute: %s", cfg.radiusKm, muted ? "ON" : "off");
  d.setCursor(4, 44); d.printf("NWS: %s", cfg.county.length() ? cfg.county.c_str() : "GPS point");
  d.setCursor(4, 56); d.printf("Loc: %s  sats %d", loc.how.c_str(), gps.satellites.isValid() ? (int)gps.satellites.value() : 0);
  d.setCursor(4, 68); d.printf("County: %s %s", geo.state.c_str(), clip(geo.county, 20).c_str());
  d.setCursor(4, 80); d.printf("Acked items: %d   Heap: %dk", (int)acked.size(), (int)(ESP.getFreeHeap() / 1024));
  footer("w WiFi  c region  u refresh  m mute");
}

void draw() {
  auto& d = M5Cardputer.Display;
  d.fillScreen(TFT_BLACK); d.setTextSize(1); d.setTextWrap(false);
  if (screenIdx == 0) drawOverview();
  else if (screenIdx <= NSRC) drawSource(screenIdx - 1);
  else drawSettings();
  dirty = false;
}

// ---------- Main ----------
void setup() {
  auto c = M5.config();
  M5Cardputer.begin(c, true);
  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Speaker.setVolume(200);
  Serial1.begin(GPS_BAUD, SERIAL_8N1, GPS_RX, GPS_TX);

  loadCfg(); loadAcks();
  if (cfg.ssid.length() == 0 || !connectWifi()) wifiSetup();
  if (!cfg.configured) regionSetup();
  msg("Getting location...", "GPS can take a few minutes");
  uint32_t t0 = millis();
  while (millis() - t0 < 8000 && !gps.location.isValid()) {   // brief wait; falls back to manual/IP
    while (Serial1.available()) gps.encode(Serial1.read());
    delay(50);
  }
  updateLocation();
}

void loop() {
  M5Cardputer.update();
  while (Serial1.available()) gps.encode(Serial1.read());

  if (M5Cardputer.BtnA.wasPressed()) { screenIdx = (screenIdx + 1) % NSCREENS; cursor = 0; showDetail = false; dirty = true; }

  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    auto st = M5Cardputer.Keyboard.keysState();
    bool onSrc = screenIdx >= 1 && screenIdx <= NSRC;
    if (showDetail) { showDetail = false; dirty = true; }
    else {
      for (char ch : st.word) {
        if (ch == '/') { screenIdx = (screenIdx + 1) % NSCREENS; cursor = 0; }
        else if (ch == ',') { screenIdx = (screenIdx + NSCREENS - 1) % NSCREENS; cursor = 0; }
        else if (ch == ';' && cursor > 0) cursor--;
        else if (ch == '.' && onSrc && cursor + 1 < (int)sources[screenIdx - 1].items.size()) cursor++;
        else if (ch >= '0' && ch <= '9') { int n = ch - '0'; if (n <= NSRC) { screenIdx = n; cursor = 0; } }
        else if (ch == 'a' && onSrc && cursor < (int)sources[screenIdx - 1].items.size()) {
          uint32_t id = sources[screenIdx - 1].items[cursor].id;
          if (!has(acked, id)) acked.push_back(id);
          saveAcks();
          if (cursor + 1 < (int)sources[screenIdx - 1].items.size()) cursor++;
        }
        else if (ch == 'x' && onSrc) {
          for (auto& it : sources[screenIdx - 1].items) if (!has(acked, it.id)) acked.push_back(it.id);
          saveAcks();
        }
        else if (ch == 'm') muted = !muted;
        else if (ch == 'u') { for (auto& s : sources) s.last = 0; }
        else if (ch == 'w') { wifiSetup(); for (auto& s : sources) s.last = 0; }
        else if (ch == 'c') { regionSetup(); }
      }
      if (st.enter && onSrc && !sources[screenIdx - 1].items.empty()) showDetail = true;
      dirty = true;
    }
  }

  serviceFetch();
  if (dirty) draw();
  delay(15);
}
