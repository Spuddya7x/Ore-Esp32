// esp32-ore-display
// LilyGo T-Display-S3 (NerdMiner V2 hardware) repurposed as an ORE mining stats display.

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <FS.h>            // WebServer.h references bare `FS` (not `fs::FS`) in its
using fs::FS;              // ETagFunction typedef on ESP32 core 3.x without bringing
#include <WebServer.h>     // it into global scope itself — pull it in here.
#include <DNSServer.h>
#include "config.h"

#define WSOL_MINT "So11111111111111111111111111111111111111112"

TFT_eSPI tft = TFT_eSPI();

// ---------- Color palette (RGB565) ----------
#define COL_BG          0x0000      // pure black
#define COL_PANEL       0x10A2      // dark blue-grey card fill
#define COL_PANEL_HI    0x1944      // slightly lighter top edge
#define COL_BORDER      0x3186      // subtle card border
#define COL_DIVIDER     0x18C3      // faint divider line
#define COL_TEXT        0xFFFF      // white
#define COL_TEXT_DIM    0xBDF7      // light grey text
#define COL_TEXT_MUTED  0x73AE      // mid grey labels
#define COL_TEXT_LABEL  0x528A      // dim labels
#define COL_GOLD        0xFEA0      // ORE accent gold
#define COL_GOLD_DIM    0x8200      // dim gold (shadow)
#define COL_AMBER       0xFD20      // amber highlight
#define COL_GREEN       0x07E6      // win green
#define COL_RED         0xFA28      // loss red
#define COL_CYAN        0x07FF      // info cyan
#define COL_ORANGE      0xFCC0      // accent orange
#define COL_MAGENTA     0xF81F

// ---------- Layout ----------
static const int HEADER_H = 26;
static const int FOOTER_H = 22;

enum Screen {
  SCREEN_STATS = 0,
  SCREEN_PORTFOLIO,
  SCREEN_PRICE,
  SCREEN_CURRENT_ML,
  SCREEN_MOTHERLODE,
  SCREEN_TOPMINER,
  SCREEN_COUNT
};
Screen currentScreen = SCREEN_STATS;

struct MinerStats {
  long roundsPlayed = -1;
  long roundsWon = -1;
  float winRate = 0.0f;                  // percentage 0-100
  double totalDeployedLamports = 0.0;
  double totalSolEarnedLamports = 0.0;
  double totalOreEarnedBase = 0.0;
  double totalOreEarned = 0.0;           // ORE
  double costPerOreSol = 0.0;            // SOL per ORE (net cost basis)
  bool valid = false;
} stats;

struct PriceInfo {
  float oreUsd = 0.0f;
  float solUsd = 0.0f;
  float change24h = 0.0f;
  bool valid = false;
} price;

struct WinHighlight {
  long roundId = -1;
  double oreEarned = 0.0;   // ORE (for aggregates: summed across winning wallets)
  long roundsAgo = -1;
  int  winnerCount = 1;     // how many tracked wallets won this round (motherlode aggregate)
  bool searched = false;    // poll completed (even if not found)
  bool found = false;

  // Diagnostics (displayed when not found, to debug)
  int httpCode = 0;
  bool parseOk = false;
  int totalRows = 0;
  int matchedRows = 0;
  char parseErr[24] = "";
};
// Aggregated highlights shown on the MOTHERLODE / TOP MINER pages (derived from the
// per-wallet highlights below).
WinHighlight lastTopMiner;
WinHighlight lastMotherlode;
long currentRoundId = -1;

// ---------- Per-wallet tracking ----------
// One entry per monitored wallet. Stats feed the summed STATS/PORTFOLIO pages;
// the per-wallet highlights feed the aggregated MOTHERLODE/TOP MINER pages. All of
// these are polled round-robin (see the scheduler in loop()).
struct WalletData {
  String address;

  // Raw stats (summed into the global `stats` aggregate).
  long   roundsPlayed = 0;
  long   roundsWon = 0;
  double deployedLamports = 0.0;
  double solEarnedLamports = 0.0;
  double oreEarned = 0.0;        // ORE
  bool   statsValid = false;
  unsigned long statsPolledAt = 0;

  // Latest known wins for this wallet. Stateful: kept between scans so a win is
  // still displayed long after it scrolls out of the incremental lookback window.
  WinHighlight motherlode;
  WinHighlight topMiner;
  bool          hlSeeded = false;   // first (deep) highlight scan done?
  unsigned long hlPolledAt = 0;
};
WalletData wallets[MAX_WALLETS];
int walletCount = 0;
bool allWalletsLoaded = false;      // every wallet has been polled for stats at least once

// Round-robin cursors + tick timers for the wallet scheduler.
int statsIdx = 0;
int hlIdx = 0;
unsigned long lastStatsTick = 0;
unsigned long lastHlTick = 0;
unsigned long lastRoundPoll = 0;

// All blocking network polling runs on a dedicated task pinned to the second
// core, so loop() (buttons + drawing) never stalls waiting on HTTPS. The poll
// task only ever raises gNeedsRedraw; loop() owns the TFT (which isn't
// thread-safe) and does every actual draw.
TaskHandle_t netTaskHandle = NULL;
volatile bool gNeedsRedraw = false;

// 24h baseline snapshot for ORE-earned delta. We snapshot when the app first
// successfully polls stats; afterwards we shift the baseline forward as 24h
// elapses, so the "24h delta" stays accurate without a historical API.
struct OreSnapshot {
  double totalOreEarned = 0.0;
  unsigned long takenAtMs = 0;
  bool valid = false;
};
OreSnapshot baseline24h;
OreSnapshot pending24h;   // next-window candidate

// Current motherlode (treasury pool) — separate from the user's last
// motherlode win which is tracked in lastMotherlode.
struct TreasuryInfo {
  double motherlodeOre = 0.0;
  bool valid = false;
} treasury;

unsigned long lastPricePoll = 0;
unsigned long lastTreasuryPoll = 0;

bool btnLeftPrev = HIGH;
bool btnRightPrev = HIGH;

// Dual-button hold tracking for factory reset.
unsigned long bothHeldSinceMs = 0;
int lastCountdownShown = -1;

// Runtime config persisted to NVS via the captive portal.
struct DeviceConfig {
  String ssid;
  String password;
  String wallet;          // one or more addresses, newline-separated (parsed into wallets[])
  bool valid = false;
  uint8_t rotation = 1;   // TFT_eSPI rotation: 1 (USB-C right) or 3 (flipped)
};
DeviceConfig cfg;

// Backlight on/off state (not persisted — always boots ON so the user can
// recover even if they previously toggled it off).
bool displayOn = true;

// Top-button gesture FSM. Action fires on release based on how long the
// button was held; a hint overlay reveals the active threshold mid-hold.
enum RBtnState { RB_IDLE, RB_PRESSED };
RBtnState rState = RB_IDLE;
unsigned long rPressMs = 0;
int rHintShown = 0;            // 0=none, 1=rotate, 2=display-toggle

Preferences prefs;
WebServer portalServer(80);
DNSServer portalDns;

// ---------- Forward decls ----------
static void updateOreBaseline();
static void parseWallets(const String& joined);
void pollWalletStats(int i);
void pollWalletHighlights(int i);
void pollCurrentRound();
static void aggregateStats();
static void aggregateHighlights();
void netTask(void* pv);
static void scanHighlight(WinHighlight& target, const String& wallet,
                          const char* filterParam, int roundLimit, bool requireTopMiner);

void redraw();
void drawHeader(const char* title);
void drawFooter();
void drawStatsScreen();
void drawPortfolioScreen();
void drawPriceScreen();
void drawHighlightScreen(const char* title, const WinHighlight& h, uint16_t accent);
void drawCurrentMotherlodeScreen();
void drawSplash(const char* msg, uint16_t msgColor);
void pollTreasury();

// Provisioning / reset
void loadConfig();
void saveConfig(const String& ssid, const String& pw, const String& wallet);
void saveRotation(uint8_t rot);
void clearConfig();
void clearWalletsKeepWifi();
void runProvisioningPortal();
void drawProvisioningScreen(const char* apSsid, IPAddress ip);
void drawResetCountdown(int secs);
void performReset();

// Top-button gesture actions
void toggleDisplay();
void rotateDisplay();
void drawHoldHint(int hint);

void setup() {
  Serial.begin(115200);

  pinMode(BTN_LEFT_PIN, INPUT_PULLUP);
  pinMode(BTN_RIGHT_PIN, INPUT_PULLUP);
  pinMode(BACKLIGHT_PIN, OUTPUT);
  digitalWrite(BACKLIGHT_PIN, HIGH);

  loadConfig();

  tft.init();
  tft.setRotation(cfg.rotation);
  tft.fillScreen(COL_BG);

  if (!cfg.valid) {
    // First boot, or post-reset: run captive portal. Does not return.
    runProvisioningPortal();
  }

  drawSplash("Connecting WiFi...", COL_TEXT_DIM);

  WiFi.mode(WIFI_STA);
  WiFi.begin(cfg.ssid.c_str(), cfg.password.c_str());
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(250);
  }

  if (WiFi.status() == WL_CONNECTED) {
    drawSplash("Connected", COL_GREEN);
    Serial.print("IP: "); Serial.println(WiFi.localIP());
  } else {
    drawSplash("WiFi failed - hold both btns to reset", COL_RED);
  }

  delay(700);
  redraw();   // show the current screen (with "loading" placeholders) immediately

  // Spin up the network poller on the OTHER core (loop runs on core 1). It owns
  // all blocking HTTPS work; loop() stays free for buttons + drawing. 16 KB stack
  // covers the TLS handshake + JSON parsing comfortably.
  xTaskCreatePinnedToCore(netTask, "net", 16384, NULL, 1, &netTaskHandle, 0);
}

void loop() {
  handleButtons();

  // The net task never touches the TFT; it just flags when data changed. All
  // drawing happens here so the SPI bus / TFT_eSPI is only used from one core.
  if (gNeedsRedraw) {
    gNeedsRedraw = false;
    redraw();
  }

  delay(10);
}

// ---------- Network poller (runs on core 0) ----------
void netTask(void* pv) {
  forceRefreshAll();   // initial burst: prices, treasury, round, first wallet

  for (;;) {
    unsigned long now = millis();

    // ---- Global (wallet-independent) polls ----
    if (now - lastPricePoll    >= POLL_PRICE_MS)    { lastPricePoll = now;    pollPrices(); }
    if (now - lastTreasuryPoll >= POLL_TREASURY_MS) { lastTreasuryPoll = now; pollTreasury(); }
    if (now - lastRoundPoll    >= POLL_ROUND_MS)    { lastRoundPoll = now;    pollCurrentRound(); }

    // ---- Per-wallet round-robin ----
    // One wallet stats fetch per tick. Each wallet is re-polled no more often than
    // POLL_STATS_MS; with many wallets the effective cadence stretches gracefully
    // (e.g. 20 wallets -> ~60s/wallet). Blocking here no longer affects the UI.
    if (walletCount > 0 && now - lastStatsTick >= STATS_TICK_MS) {
      lastStatsTick = now;
      for (int n = 0; n < walletCount; n++) {
        int i = (statsIdx + n) % walletCount;
        if (wallets[i].statsPolledAt == 0 || now - wallets[i].statsPolledAt >= POLL_STATS_MS) {
          pollWalletStats(i);
          statsIdx = (i + 1) % walletCount;
          break;
        }
      }
    }

    // Same round-robin, but for the (rarer, heavier) highlight scans.
    if (walletCount > 0 && now - lastHlTick >= HL_TICK_MS) {
      lastHlTick = now;
      for (int n = 0; n < walletCount; n++) {
        int i = (hlIdx + n) % walletCount;
        if (wallets[i].hlPolledAt == 0 || now - wallets[i].hlPolledAt >= POLL_HIGHLIGHTS_MS) {
          pollWalletHighlights(i);
          hlIdx = (i + 1) % walletCount;
          break;
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50));   // yield to the scheduler / WiFi stack
  }
}

// ---------- Buttons ----------
void handleButtons() {
  bool l = digitalRead(BTN_LEFT_PIN);
  bool r = digitalRead(BTN_RIGHT_PIN);
  unsigned long now = millis();

  // Wake-on-press: if the backlight is off, any press just turns it back on
  // and consumes the input so no page-change / gesture also fires.
  if (!displayOn && (l == LOW || r == LOW)) {
    displayOn = true;
    digitalWrite(BACKLIGHT_PIN, HIGH);
    redraw();
    rState = RB_IDLE;
    bothHeldSinceMs = 0;
    lastCountdownShown = -1;
    btnLeftPrev = l;
    btnRightPrev = r;
    return;
  }

  // Both buttons held → run reset countdown (preempts everything). This clears
  // the wallet list but KEEPS Wi-Fi, dropping back into setup with credentials
  // pre-filled. A full Wi-Fi wipe is done from the setup page itself.
  if (l == LOW && r == LOW) {
    if (bothHeldSinceMs == 0) bothHeldSinceMs = now;
    unsigned long elapsed = now - bothHeldSinceMs;

    if (elapsed >= RESET_HOLD_MS) {
      performReset();   // does not return
      return;
    }
    if (elapsed >= 200) {
      int secsLeft = (int)((RESET_HOLD_MS - elapsed + 999) / 1000);
      if (secsLeft != lastCountdownShown) {
        drawResetCountdown(secsLeft);
        lastCountdownShown = secsLeft;
      }
    }
    // Drop the single-button FSM so it doesn't fire on release.
    rState = RB_IDLE;
    btnLeftPrev = l;
    btnRightPrev = r;
    return;
  }

  // Released mid-countdown → restore underlying screen.
  if (bothHeldSinceMs != 0) {
    bothHeldSinceMs = 0;
    lastCountdownShown = -1;
    rState = RB_IDLE;
    redraw();
    btnLeftPrev = l;
    btnRightPrev = r;
    return;
  }

  // Bottom button (BTN_LEFT_PIN): simple click = prev page.
  if (btnLeftPrev == HIGH && l == LOW) {
    currentScreen = (Screen)((currentScreen + SCREEN_COUNT - 1) % SCREEN_COUNT);
    redraw();
  }

  // Top button (BTN_RIGHT_PIN): action fires on release, based on hold time.
  bool rPressEdge   = (btnRightPrev == HIGH && r == LOW);
  bool rReleaseEdge = (btnRightPrev == LOW  && r == HIGH);

  switch (rState) {
    case RB_IDLE:
      if (rPressEdge) {
        rPressMs = now;
        rHintShown = 0;
        rState = RB_PRESSED;
      }
      break;

    case RB_PRESSED: {
      unsigned long elapsed = now - rPressMs;

      if (rReleaseEdge) {
        if (elapsed < ROTATE_HOLD_MS) {
          currentScreen = (Screen)((currentScreen + 1) % SCREEN_COUNT);
          redraw();
        } else if (elapsed < DISPLAY_HOLD_MS) {
          rotateDisplay();   // includes redraw, clears any hint
        } else {
          toggleDisplay();
          if (displayOn) redraw();
        }
        rHintShown = 0;
        rState = RB_IDLE;
      } else {
        // Still held — update the hint overlay if a threshold was crossed.
        int hint = 0;
        if (elapsed >= DISPLAY_HOLD_MS)     hint = 2;
        else if (elapsed >= ROTATE_HOLD_MS) hint = 1;
        if (hint != rHintShown) {
          if (hint == 0) redraw();        // shouldn't happen mid-press, but safe
          else if (rHintShown != 0) {
            redraw();                     // erase the previous hint before drawing new
            drawHoldHint(hint);
          } else {
            drawHoldHint(hint);
          }
          rHintShown = hint;
        }
      }
      break;
    }
  }

  btnLeftPrev = l;
  btnRightPrev = r;
}

void toggleDisplay() {
  displayOn = !displayOn;
  digitalWrite(BACKLIGHT_PIN, displayOn ? HIGH : LOW);
}

void rotateDisplay() {
  cfg.rotation = (cfg.rotation == 1) ? 3 : 1;
  tft.setRotation(cfg.rotation);
  saveRotation(cfg.rotation);
  redraw();
}

void forceRefreshAll() {
  pollPrices();
  pollTreasury();
  pollCurrentRound();
  // Seed the first wallet immediately so a screen has data within ~1s; the
  // round-robin scheduler in netTask() fills in the remaining wallets over the
  // first sweep (and progressively populates the summed aggregates).
  if (walletCount > 0) pollWalletStats(0);
}

// ---------- HTTPS GET ----------
bool httpsGet(const String& url, String& out) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.setUserAgent("esp32-ore-display/1.0");
  if (!http.begin(client, url)) return false;

  int code = http.GET();
  if (code == 200) {
    out = http.getString();
    http.end();
    return true;
  }
  Serial.printf("GET %s -> %d\n", url.c_str(), code);
  http.end();
  return false;
}

// ---------- Polls ----------
// Poll one wallet's stats and fold them into the aggregate. Uses two endpoints
// because the figures we want live in different places:
//   /miner/{wallet}                -> rewards_ore + refined_ore (held ORE), lifetime SOL
//   /history/miner/{wallet}/stats  -> rounds_played / rounds_won
// "Held ORE" = current balance in the miner account (rewards not yet refined +
// refined), which is what the ore-stats site shows. NOT lifetime_rewards_ore /
// total_ore_earned — those count ORE the miner may have since sold/withdrawn.
void pollWalletStats(int i) {
  if (i < 0 || i >= walletCount) return;
  WalletData& w = wallets[i];
  w.statsPolledAt = millis();   // stamp first so a failed fetch still rotates the queue

  bool ok = false;
  String body;

  // 1) Held ORE + lifetime SOL money figures.
  String url = String("https://api.ore-stats.com/miner/") + w.address;
  if (httpsGet(url, body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
      JsonObject obj = doc.as<JsonObject>();
      if (!obj.isNull() && !obj["rewards_ore"].isNull()) {
        double rewardsOre = obj["rewards_ore"].as<double>();   // unrefined rewards
        double refinedOre = obj["refined_ore"].as<double>();   // refined balance
        w.oreEarned         = (rewardsOre + refinedOre) / 1e11;          // ORE held (11 decimals)
        w.deployedLamports  = obj["lifetime_deployed"].as<double>();     // lamports
        w.solEarnedLamports = obj["lifetime_rewards_sol"].as<double>();  // lamports
        ok = true;
      }
    }
  }

  // 2) Round counts (not present in /miner).
  url = String("https://api.ore-stats.com/history/miner/") + w.address + "/stats";
  if (httpsGet(url, body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
      JsonObject obj = doc.is<JsonArray>() ? doc[0].as<JsonObject>() : doc.as<JsonObject>();
      if (!obj.isNull()) {
        w.roundsPlayed = obj["rounds_played"].as<long>();
        w.roundsWon    = obj["rounds_won"].as<long>();
        ok = true;
      }
    }
  }

  if (!ok) return;            // both fetches failed — keep prior values, retry next sweep
  w.statsValid = true;

  aggregateStats();
  gNeedsRedraw = true;
}

// Sum every valid wallet into the global `stats` aggregate that the STATS and
// PORTFOLIO screens read. Win rate and net-cost basis are recomputed from the
// sums (matches minemore's costPerOre formula on the combined totals).
static void aggregateStats() {
  long played = 0, won = 0;
  double dep = 0, sol = 0, ore = 0;
  int validCount = 0;

  for (int i = 0; i < walletCount; i++) {
    if (!wallets[i].statsValid) continue;
    played += wallets[i].roundsPlayed;
    won    += wallets[i].roundsWon;
    dep    += wallets[i].deployedLamports;
    sol    += wallets[i].solEarnedLamports;
    ore    += wallets[i].oreEarned;
    validCount++;
  }

  if (validCount == 0) { stats.valid = false; return; }

  stats.roundsPlayed           = played;
  stats.roundsWon              = won;
  stats.totalDeployedLamports  = dep;
  stats.totalSolEarnedLamports = sol;
  stats.totalOreEarned         = ore;
  stats.totalOreEarnedBase     = ore * 1e11;
  stats.winRate = played > 0 ? (float)((double)won / (double)played * 100.0) : 0.0f;

  if (ore > 0) {
    double netSolCostLamports = dep - sol;
    if (netSolCostLamports < 0) netSolCostLamports = 0;   // profitable -> ORE is "free"
    stats.costPerOreSol = (netSolCostLamports / 1e9) / ore;
  } else {
    stats.costPerOreSol = 0;
  }
  stats.valid = true;

  // Only seed/advance the 24h ORE baseline once every wallet has reported at
  // least once — otherwise the aggregate jumps as wallets load during the first
  // sweep and would poison the baseline with a fake delta.
  if (validCount == walletCount) {
    allWalletsLoaded = true;
    updateOreBaseline();
  }
}

// Maintain a sliding 24h baseline of totalOreEarned. Initialized on first poll;
// once 24h has elapsed since the baseline was taken, slide the window forward.
static void updateOreBaseline() {
  unsigned long now = millis();
  const unsigned long DAY_MS = 24UL * 60UL * 60UL * 1000UL;
  if (!baseline24h.valid) {
    baseline24h.totalOreEarned = stats.totalOreEarned;
    baseline24h.takenAtMs = now;
    baseline24h.valid = true;
    pending24h = baseline24h;
    return;
  }
  // Stage a candidate 12h after the current baseline so when we eventually
  // promote it the window remains close to 24h wide rather than restarting.
  if (now - baseline24h.takenAtMs >= DAY_MS / 2 && !pending24h.valid) {
    pending24h.totalOreEarned = stats.totalOreEarned;
    pending24h.takenAtMs = now;
    pending24h.valid = true;
  }
  if (now - baseline24h.takenAtMs >= DAY_MS && pending24h.valid) {
    baseline24h = pending24h;
    pending24h.valid = false;
  }
}

void pollPrices() {
  bool anyOk = false;
  String body;

  String url = String("https://api.jup.ag/tokens/v2/search?query=") + ORE_MINT;
  if (httpsGet(url, body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
      JsonObject obj = doc.is<JsonArray>() ? doc[0].as<JsonObject>() : doc.as<JsonObject>();
      if (!obj.isNull()) {
        price.oreUsd = obj["usdPrice"] | obj["price"] | 0.0f;
        price.change24h = obj["priceChange24h"] | obj["stats24h"]["priceChange"] | 0.0f;
        anyOk = true;
      }
    }
  }

  url = String("https://api.jup.ag/tokens/v2/search?query=") + WSOL_MINT;
  if (httpsGet(url, body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
      JsonObject obj = doc.is<JsonArray>() ? doc[0].as<JsonObject>() : doc.as<JsonObject>();
      if (!obj.isNull()) {
        price.solUsd = obj["usdPrice"] | obj["price"] | 0.0f;
        anyOk = true;
      }
    }
  }

  if (anyOk) {
    price.valid = (price.oreUsd > 0);
    gNeedsRedraw = true;
  }
}

// Scan a wallet's recent winning deployments for the most-recent matching win.
// STATEFUL: we never clear an existing `target` win — we only overwrite it when a
// strictly newer round turns up. That's what lets the lookback window be small: it
// only has to span the gap since the last scan, not all the way back to the last
// win. `winner_only=true` does NOT filter rows server-side (it just selects rounds
// where the miner won), so we filter on is_winner / is_top_miner client-side.
static void scanHighlight(WinHighlight& target, const String& wallet,
                          const char* filterParam, int roundLimit, bool requireTopMiner) {
  target.searched = true;
  target.httpCode = 0;
  target.parseOk = false;
  target.totalRows = 0;
  target.matchedRows = 0;
  target.parseErr[0] = 0;

  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.setUserAgent("esp32-ore-display/1.0");
  http.useHTTP10(true);                          // avoid chunked transfer encoding
  http.addHeader("Accept-Encoding", "identity"); // disable gzip

  String url = String("https://api.ore-stats.com/history/miner/") + wallet +
               "/deployments?winner_only=true&" + filterParam +
               "&round_limit=" + String(roundLimit);

  if (!http.begin(client, url)) return;
  int code = http.GET();
  target.httpCode = code;
  if (code != 200) { http.end(); return; }

  // Load full response into String first to avoid mid-stream cut-offs.
  String body = http.getString();
  http.end();
  if (body.length() == 0) {
    strcpy(target.parseErr, "EmptyResponse");
    return;
  }

  JsonDocument filter;
  filter["data"][0]["round_id"]     = true;
  filter["data"][0]["ore_earned"]   = true;
  filter["data"][0]["is_winner"]    = true;
  filter["data"][0]["is_top_miner"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body,
                                             DeserializationOption::Filter(filter));
  strncpy(target.parseErr, err.c_str(), sizeof(target.parseErr) - 1);
  if (err) return;
  target.parseOk = true;

  long maxRid = -1;
  double maxOre = 0;
  for (JsonObject dep : doc["data"].as<JsonArray>()) {
    target.totalRows++;
    if (!(dep["is_winner"] | false)) continue;
    if (requireTopMiner && !(dep["is_top_miner"] | false)) continue;
    target.matchedRows++;
    long rid = dep["round_id"] | -1L;
    if (rid > maxRid) {
      maxRid = rid;
      maxOre = dep["ore_earned"].as<double>() / 1e11;
    }
  }

  // Commit only if this beats what we already hold; otherwise keep the prior win.
  if (maxRid > target.roundId) {
    target.roundId = maxRid;
    target.oreEarned = maxOre;
    target.found = true;
  }
  // Refresh "ago" even when nothing new turned up, since currentRoundId advances.
  if (target.found) {
    target.roundsAgo = currentRoundId > 0 ? (currentRoundId - target.roundId) : -1;
  }
}

// Latest global round id (for the "AGO" calc). Polled on its own cadence.
void pollCurrentRound() {
  String body;
  if (!httpsGet("https://api.ore-stats.com/history/rounds?order=desc&limit=1", body)) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;
  JsonArray arr = doc["data"].is<JsonArray>() ? doc["data"].as<JsonArray>()
                                              : doc.as<JsonArray>();
  if (arr.size() > 0) {
    currentRoundId = arr[0]["round_id"] | currentRoundId;
  }
}

// Poll one wallet's motherlode + top-miner highlights, then re-aggregate.
void pollWalletHighlights(int i) {
  if (i < 0 || i >= walletCount) return;
  WalletData& w = wallets[i];
  w.hlPolledAt = millis();

  // First scan per wallet uses the deep seed window to surface an existing win;
  // afterwards the cheap incremental window is enough since we remember wins.
  int tmLimit = w.hlSeeded ? HL_TM_ROUND_LIMIT : HL_TM_SEED_LIMIT;
  scanHighlight(w.motherlode, w.address, "motherlode_only=true", HL_ML_ROUND_LIMIT, false);
  scanHighlight(w.topMiner,   w.address, "base_ore_only=true",   tmLimit,           true);
  w.hlSeeded = true;

  aggregateHighlights();
  gNeedsRedraw = true;
}

// Derive the MOTHERLODE / TOP MINER pages from the per-wallet highlights.
//   TOP MINER  -> the single most-recent top-miner win across all wallets.
//   MOTHERLODE -> the latest motherlode round any wallet won, with ORE summed
//                 across every wallet that won that same round (winnerCount).
static void aggregateHighlights() {
  // ---- Top miner: latest single win across wallets ----
  WinHighlight tm;                 // defaults: found=false, roundId=-1
  bool tmSearched = false;
  for (int i = 0; i < walletCount; i++) {
    if (wallets[i].topMiner.searched) tmSearched = true;
    if (wallets[i].topMiner.found && wallets[i].topMiner.roundId > tm.roundId) {
      tm.roundId   = wallets[i].topMiner.roundId;
      tm.oreEarned = wallets[i].topMiner.oreEarned;
      tm.found = true;
    }
  }
  tm.searched = tmSearched;
  tm.winnerCount = 1;
  if (tm.found) tm.roundsAgo = currentRoundId > 0 ? (currentRoundId - tm.roundId) : -1;
  else { tm.httpCode = 200; tm.parseOk = true; }
  lastTopMiner = tm;

  // ---- Motherlode: latest round, ORE summed across all wallets that won it ----
  long bestMl = -1;
  bool mlSearched = false;
  for (int i = 0; i < walletCount; i++) {
    if (wallets[i].motherlode.searched) mlSearched = true;
    if (wallets[i].motherlode.found && wallets[i].motherlode.roundId > bestMl) {
      bestMl = wallets[i].motherlode.roundId;
    }
  }
  WinHighlight ml;
  ml.searched = mlSearched;
  if (bestMl >= 0) {
    double sumOre = 0;
    int winners = 0;
    for (int i = 0; i < walletCount; i++) {
      if (wallets[i].motherlode.found && wallets[i].motherlode.roundId == bestMl) {
        sumOre += wallets[i].motherlode.oreEarned;
        winners++;
      }
    }
    ml.roundId = bestMl;
    ml.oreEarned = sumOre;
    ml.winnerCount = winners;
    ml.roundsAgo = currentRoundId > 0 ? (currentRoundId - bestMl) : -1;
    ml.found = true;
  } else {
    ml.httpCode = 200; ml.parseOk = true;
  }
  lastMotherlode = ml;
}

// Current motherlode pool size (the prize that accumulates until someone wins).
// API returns motherlode in base units (11 decimals like ORE).
void pollTreasury() {
  String body;
  if (!httpsGet("https://api.ore-stats.com/treasury", body)) return;

  JsonDocument doc;
  if (deserializeJson(doc, body)) return;

  double ml = doc["motherlode"].as<double>();
  treasury.motherlodeOre = ml / 1e11;
  treasury.valid = true;

  gNeedsRedraw = true;
}

static String formatTimeAgo(long roundsAgo) {
  if (roundsAgo < 0) return "?";
  long secs = roundsAgo * (long)ORE_ROUND_SECONDS;
  if (secs < 60)   return String(secs) + "s ago";
  long mins = secs / 60;
  if (mins < 60)   return String(mins) + "m ago";
  long hours = mins / 60;
  if (hours < 24)  return String(hours) + "h ago";
  long days = hours / 24;
  return String(days) + "d ago";
}

// ============================================================
// ---------- Drawing primitives ------------------------------
// ============================================================

// Horizontal gradient line: dim at edges, bright in the center.
static void drawGradLine(int x, int y, int w, uint16_t edgeCol, uint16_t centerCol) {
  int half = w / 2;
  if (half < 1) return;
  for (int i = 0; i < w; i++) {
    int dist = abs(i - half);
    int alpha = 255 - (dist * 235 / half);
    if (alpha < 12) alpha = 12;
    uint16_t c = tft.alphaBlend((uint8_t)alpha, centerCol, edgeCol);
    tft.drawPixel(x + i, y, c);
  }
}

// ORE token mark: a hollow ring with two short stubs poking out along the
// 45° diagonal (upper-right and lower-left). The interior of the ring is
// empty — the stubs do NOT continue across the middle.
//   s        = outer radius of the ring
//   fillCol  = stroke / fill colour
//   edgeCol  = outer edge colour (use same as fillCol for a clean silhouette)
static void drawOreLogo(int cx, int cy, int s, uint16_t fillCol, uint16_t edgeCol) {
  int strokeT = (int)(s * 0.30f + 0.5f);
  if (strokeT < 2) strokeT = 2;
  if (strokeT > s) strokeT = s;

  int stub = (int)(s * 0.15f + 0.5f);
  if (stub < 1) stub = 1;

  // Ring (outer disc minus inner disc).
  tft.fillCircle(cx, cy, s, fillCol);
  if (s - strokeT > 0) {
    tft.fillCircle(cx, cy, s - strokeT, COL_BG);
  }

  // Diagonal bar from upper-right to lower-left, extending `stub` past the
  // ring on each end. Drawn as a parallelogram (two triangles). We'll then
  // re-carve the interior so only the protruding ends remain visible.
  float reach = s + stub;
  int ex = (int)(reach * 0.7071f + 0.5f);
  int hx = (int)(0.7071f * (strokeT * 0.5f) + 0.5f);
  if (hx < 1) hx = 1;
  int hy = hx;

  int ax = cx + ex, ay = cy - ex;   // upper-right end centre
  int bx = cx - ex, by = cy + ex;   // lower-left  end centre

  int v0x = ax - hx, v0y = ay - hy;
  int v1x = ax + hx, v1y = ay + hy;
  int v2x = bx + hx, v2y = by + hy;
  int v3x = bx - hx, v3y = by - hy;
  tft.fillTriangle(v0x, v0y, v1x, v1y, v2x, v2y, fillCol);
  tft.fillTriangle(v0x, v0y, v2x, v2y, v3x, v3y, fillCol);

  // Re-carve interior so only the nubs outside the ring remain.
  if (s - strokeT > 0) {
    tft.fillCircle(cx, cy, s - strokeT, COL_BG);
  }

  // Re-stamp outer edge so the ring stays clean.
  tft.drawCircle(cx, cy, s, edgeCol);
}

// WiFi signal bars (4 ascending). Green when connected, faded when not.
static void drawWifiBars(int x, int y, bool connected) {
  uint16_t on  = connected ? COL_GREEN     : COL_TEXT_LABEL;
  uint16_t off = connected ? COL_GREEN     : 0x2944;
  tft.fillRect(x,      y + 9, 2, 3,  on);
  tft.fillRect(x + 4,  y + 6, 2, 6,  on);
  tft.fillRect(x + 8,  y + 3, 2, 9,  on);
  tft.fillRect(x + 12, y,     2, 12, on);
  if (!connected) {
    // dim them all
    for (int i = 0; i < 4; i++) {
      tft.drawRect(x + i * 4, y + (3 - i) * 3, 2, (i + 1) * 3, off);
    }
  }
}

// Page indicator: small dots with the active one filled in accent gold.
static void drawPageDots(int cx, int cy, int active, int count) {
  const int gap = 10;
  int totalW = (count - 1) * gap;
  int x0 = cx - totalW / 2;
  for (int i = 0; i < count; i++) {
    int px = x0 + i * gap;
    if (i == active) {
      tft.fillCircle(px, cy, 3, COL_GOLD);
      tft.drawCircle(px, cy, 4, tft.alphaBlend(120, COL_GOLD, COL_BG));
    } else {
      tft.fillCircle(px, cy, 2, 0x4208);
    }
  }
}

// Rounded card panel with subtle border + thin accent stripe at the top.
static void drawCard(int x, int y, int w, int h, uint16_t accent) {
  tft.fillRoundRect(x, y, w, h, 5, COL_PANEL);
  tft.drawRoundRect(x, y, w, h, 5, COL_BORDER);
  // top accent stripe (centered, fades at ends)
  int stripeW = w - 28;
  int sx = x + 14;
  for (int i = 0; i < stripeW; i++) {
    int dist = abs(i - stripeW / 2);
    int alpha = 255 - (dist * 220 / (stripeW / 2 + 1));
    if (alpha < 30) alpha = 30;
    uint16_t c = tft.alphaBlend((uint8_t)alpha, accent, COL_PANEL);
    tft.drawPixel(sx + i, y + 2, c);
  }
}

// Thin pill-shaped progress bar.
static void drawProgressBar(int x, int y, int w, int h, float pct, uint16_t col) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  tft.fillRoundRect(x, y, w, h, h / 2, 0x18C3);
  int fillW = (int)((pct / 100.0f) * w);
  if (fillW < h && pct > 0) fillW = h;
  if (fillW > w) fillW = w;
  if (fillW > 0) tft.fillRoundRect(x, y, fillW, h, h / 2, col);
}

// Filled triangle pointing up or down.
static void drawTrendArrow(int cx, int cy, int s, bool up, uint16_t col) {
  if (up) {
    tft.fillTriangle(cx - s, cy + s / 2, cx + s, cy + s / 2, cx, cy - s / 2 - 1, col);
  } else {
    tft.fillTriangle(cx - s, cy - s / 2, cx + s, cy - s / 2, cx, cy + s / 2 + 1, col);
  }
}

// ============================================================
// ---------- Top-level redraw --------------------------------
// ============================================================

void redraw() {
  tft.fillScreen(COL_BG);
  switch (currentScreen) {
    case SCREEN_STATS:       drawStatsScreen();      break;
    case SCREEN_PORTFOLIO:   drawPortfolioScreen();  break;
    case SCREEN_PRICE:       drawPriceScreen();      break;
    case SCREEN_CURRENT_ML:  drawCurrentMotherlodeScreen(); break;
    case SCREEN_MOTHERLODE:  drawHighlightScreen("MOTHERLODE", lastMotherlode, COL_GOLD);   break;
    case SCREEN_TOPMINER:    drawHighlightScreen("TOP MINER",  lastTopMiner,  COL_ORANGE); break;
    default: break;
  }
  drawFooter();
}

// ============================================================
// ---------- Header / Footer / Splash ------------------------
// ============================================================

void drawHeader(const char* title) {
  // Header strip (transparent over black, drawn elements only)
  drawOreLogo(12, HEADER_H / 2 - 1, 7, COL_TEXT, COL_TEXT);

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.drawString(title, 26, HEADER_H / 2, 2);

  // Tiny ORE / SOL inline pill in the upper-right area when both prices known.
  if (price.valid && price.solUsd > 0) {
    char tag[16];
    float ratio = price.oreUsd / price.solUsd;
    snprintf(tag, sizeof(tag), "%.5f", ratio);
    int tw = tft.textWidth(tag, 1) + 4;
    int pillX = tft.width() - 24 - tw - 6;
    int pillY = (HEADER_H - 12) / 2 - 1;
    tft.drawRoundRect(pillX, pillY, tw + 4, 12, 3, COL_BORDER);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_CYAN, COL_BG);
    tft.drawString(tag, pillX + (tw + 4) / 2, pillY + 6, 1);
  }

  drawWifiBars(tft.width() - 18, (HEADER_H - 14) / 2 - 1, WiFi.status() == WL_CONNECTED);

  // Gradient accent line below header.
  drawGradLine(0, HEADER_H - 1, tft.width(), COL_BG, COL_GOLD);
}

void drawFooter() {
  const char* names[] = { "STATS", "PORTFOLIO", "PRICE", "ML POOL", "MOTHERLODE", "TOP MINER" };
  int y0 = tft.height() - FOOTER_H;

  // Faint divider line above footer.
  drawGradLine(0, y0, tft.width(), COL_BG, COL_GOLD_DIM);

  // Active screen name on the left.
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_TEXT_DIM, COL_BG);
  tft.drawString(names[currentScreen], 10, y0 + FOOTER_H / 2 + 1, 2);

  // Page dots towards right.
  drawPageDots(tft.width() - 36, y0 + FOOTER_H / 2 + 1, currentScreen, SCREEN_COUNT);
}

void drawSplash(const char* msg, uint16_t msgColor) {
  tft.fillScreen(COL_BG);
  int cx = tft.width() / 2;
  int cy = tft.height() / 2;

  // Big centered ORE diamond
  drawOreLogo(cx, cy - 22, 22, COL_TEXT, COL_TEXT);

  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.drawString("ORE DISPLAY", cx, cy + 18, 4);

  tft.setTextColor(msgColor, COL_BG);
  tft.drawString(msg, cx, cy + 46, 2);

  // Accent line under title
  drawGradLine(cx - 80, cy + 32, 160, COL_BG, COL_GOLD);
}

// ============================================================
// ---------- Screens -----------------------------------------
// ============================================================

void drawStatsScreen() {
  drawHeader("MINER STATS");

  int contentY = HEADER_H + 4;
  int contentH = tft.height() - HEADER_H - FOOTER_H - 6;

  if (!stats.valid) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_BG);
    tft.drawString("Loading stats...", tft.width() / 2, contentY + contentH / 2, 4);
    return;
  }

  // Format values.
  char played[16], won[16], winPct[16], oreBuf[16], costBuf[20];
  snprintf(played, sizeof(played), "%ld", stats.roundsPlayed);
  snprintf(won,    sizeof(won),    "%ld", stats.roundsWon);
  snprintf(winPct, sizeof(winPct), "%.1f%%", stats.winRate);
  if (stats.totalOreEarned >= 1000.0)      snprintf(oreBuf, sizeof(oreBuf), "%.0f", stats.totalOreEarned);
  else if (stats.totalOreEarned >= 10.0)   snprintf(oreBuf, sizeof(oreBuf), "%.1f", stats.totalOreEarned);
  else                                     snprintf(oreBuf, sizeof(oreBuf), "%.2f", stats.totalOreEarned);
  snprintf(costBuf, sizeof(costBuf), "%.4f", stats.costPerOreSol);

  // 2x2 grid layout.
  int margin = 6;
  int gap = 4;
  int cardW = (tft.width() - margin * 2 - gap) / 2;
  int cardH = (contentH - gap) / 2;
  int x1 = margin;
  int x2 = margin + cardW + gap;
  int y1 = contentY;
  int y2 = contentY + cardH + gap;

  // --- PLAYED ---
  drawCard(x1, y1, cardW, cardH, COL_CYAN);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("PLAYED", x1 + cardW / 2, y1 + 7, 2);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_CYAN, COL_PANEL);
  tft.drawString(played, x1 + cardW / 2, y1 + cardH / 2 + 12, 4);

  // --- WON (with win-rate progress bar) ---
  drawCard(x2, y1, cardW, cardH, COL_GREEN);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("WON", x2 + cardW / 2, y1 + 7, 2);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_GREEN, COL_PANEL);
  tft.drawString(won, x2 + cardW / 2, y1 + cardH / 2 + 2, 4);
  // Win-rate label and bar at the bottom (shifted down to clear the value).
  tft.setTextDatum(BL_DATUM);
  tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
  tft.drawString(winPct, x2 + 10, y1 + cardH - 2, 2);
  drawProgressBar(x2 + 10 + tft.textWidth(winPct, 2) + 6,
                  y1 + cardH - 9,
                  cardW - 24 - tft.textWidth(winPct, 2),
                  4, stats.winRate, COL_GREEN);

  // --- ORE held ---
  drawCard(x1, y2, cardW, cardH, COL_GOLD);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("ORE HELD", x1 + cardW / 2, y2 + 7, 2);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  tft.drawString(oreBuf, x1 + cardW / 2, y2 + cardH / 2 + 12, 4);
  // Small diamond next to label
  drawOreLogo(x1 + 14, y2 + 11, 4, COL_TEXT, COL_TEXT);

  // --- SOL / ORE ---
  drawCard(x2, y2, cardW, cardH, COL_ORANGE);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("SOL / ORE", x2 + cardW / 2, y2 + 7, 2);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_ORANGE, COL_PANEL);
  tft.drawString(costBuf, x2 + cardW / 2, y2 + cardH / 2 + 12, 4);
  // "net cost" caption
  tft.setTextDatum(BC_DATUM);
  tft.setTextColor(COL_TEXT_LABEL, COL_PANEL);
  tft.drawString("net cost", x2 + cardW / 2, y2 + cardH - 4, 1);
}

void drawPortfolioScreen() {
  drawHeader("PORTFOLIO");

  int contentY = HEADER_H + 4;
  int contentH = tft.height() - HEADER_H - FOOTER_H - 6;
  int cardX = 6, cardW = tft.width() - 12;

  drawCard(cardX, contentY, cardW, contentH, COL_GOLD);

  if (!stats.valid || !price.valid) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("Loading portfolio...", cardX + cardW / 2,
                   contentY + contentH / 2, 4);
    return;
  }

  // ---- Derived figures ----
  double usdValue = stats.totalOreEarned * price.oreUsd;

  // 24h price-driven $ change on the *current* ORE holdings:
  //   oreUsd_24h_ago ≈ oreUsd / (1 + change24h/100)
  double chgFrac = price.change24h / 100.0;
  double oreUsd24hAgo = (1.0 + chgFrac) != 0.0 ? price.oreUsd / (1.0 + chgFrac)
                                                : price.oreUsd;
  double priceDelta24hUsd = (price.oreUsd - oreUsd24hAgo) * stats.totalOreEarned;

  // 24h ORE-earned delta — derived from a sliding baseline that only becomes
  // meaningful after the device has been running ~15 minutes.
  bool oreDeltaKnown = false;
  double oreDelta24h = 0.0;
  if (baseline24h.valid) {
    unsigned long age = millis() - baseline24h.takenAtMs;
    if (age >= 15UL * 60UL * 1000UL) {
      oreDelta24h = stats.totalOreEarned - baseline24h.totalOreEarned;
      oreDeltaKnown = true;
    }
  }
  double earnDelta24hUsd = oreDeltaKnown ? oreDelta24h * price.oreUsd : 0.0;
  double totalDelta24hUsd = priceDelta24hUsd + earnDelta24hUsd;

  char buf[40];

  // ---- Top-right 24h price-change pill ----
  uint16_t chgCol = price.change24h >= 0 ? COL_GREEN : COL_RED;
  snprintf(buf, sizeof(buf), "%+.2f%%", price.change24h);
  int pctW = tft.textWidth(buf, 2);
  int pctX = cardX + cardW - 12 - pctW;
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(chgCol, COL_PANEL);
  tft.drawString(buf, pctX, contentY + 8, 2);
  drawTrendArrow(pctX - 9, contentY + 8 + 8, 5, price.change24h >= 0, chgCol);
  // small "24H" label above pct
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(COL_TEXT_LABEL, COL_PANEL);
  tft.drawString("24H", cardX + cardW - 12, contentY + 22, 1);

  // ---- Big USD value (centered) ----
  // Use font 4 for "$", font 6 for the numeric portion. Format with a thousands
  // separator so larger portfolios still read cleanly on the small display.
  if (usdValue >= 1000.0) {
    // Thousands and up: drop the pennies — round to the nearest dollar. A
    // five-figure portfolio doesn't care about cents and it keeps the big
    // font-6 value narrow enough to stay on screen.
    long whole = (long)(usdValue + 0.5);
    // Space (not comma) as the thousands separator: font 6 has no comma glyph,
    // but it does render a space, so "1 234 567" shows correctly on-device.
    if (whole >= 1000000) {
      snprintf(buf, sizeof(buf), "%ld %03ld %03ld",
               whole / 1000000, (whole / 1000) % 1000, whole % 1000);
    } else {
      snprintf(buf, sizeof(buf), "%ld %03ld", whole / 1000, whole % 1000);
    }
  } else {
    snprintf(buf, sizeof(buf), "%.2f", usdValue);
  }

  int dollarW = tft.textWidth("$", 4);
  int numW    = tft.textWidth(buf, 6);
  int totalW  = dollarW + 2 + numW;
  int valLeft = cardX + (cardW - totalW) / 2;
  int valY    = contentY + 38;

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  tft.drawString("$", valLeft, valY - 5, 4);
  tft.drawString(buf, valLeft + dollarW + 2, valY, 6);

  // ---- 24h USD delta under big value ----
  tft.setTextDatum(MC_DATUM);
  if (oreDeltaKnown) {
    uint16_t deltaCol = totalDelta24hUsd >= 0 ? COL_GREEN : COL_RED;
    snprintf(buf, sizeof(buf), "%+.2f USD  (24h)", totalDelta24hUsd);
    tft.setTextColor(deltaCol, COL_PANEL);
    tft.drawString(buf, cardX + cardW / 2, contentY + 62, 2);
  } else {
    // Only the price-driven portion is meaningful before the baseline warms up.
    uint16_t deltaCol = priceDelta24hUsd >= 0 ? COL_GREEN : COL_RED;
    snprintf(buf, sizeof(buf), "%+.2f USD  (price 24h)", priceDelta24hUsd);
    tft.setTextColor(deltaCol, COL_PANEL);
    tft.drawString(buf, cardX + cardW / 2, contentY + 62, 2);
  }

  // ---- Divider ----
  tft.drawFastHLine(cardX + 18, contentY + 78, cardW - 36, COL_DIVIDER);

  // ---- Bottom row: ORE held (left) | 24h ORE earned (right) ----
  int rowY = contentY + 88;
  // Mini logo before ORE label
  drawOreLogo(cardX + 16, rowY + 6, 5, COL_TEXT, COL_TEXT);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("ORE", cardX + 26, rowY, 2);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  if (stats.totalOreEarned >= 1000.0)    snprintf(buf, sizeof(buf), "%.0f", stats.totalOreEarned);
  else if (stats.totalOreEarned >= 10.0) snprintf(buf, sizeof(buf), "%.1f", stats.totalOreEarned);
  else                                   snprintf(buf, sizeof(buf), "%.2f", stats.totalOreEarned);
  tft.drawString(buf, cardX + 26 + tft.textWidth("ORE ", 2), rowY, 2);

  // Right side: 24h ORE earned. Render value first (right-aligned to card edge),
  // then place the "24H" label to its left so it reads "24H +5.20 ORE".
  uint16_t oreCol;
  if (oreDeltaKnown) {
    oreCol = oreDelta24h > 0 ? COL_GREEN : COL_TEXT_DIM;
    if      (oreDelta24h >= 100.0) snprintf(buf, sizeof(buf), "%+.1f ORE", oreDelta24h);
    else if (oreDelta24h >= 1.0)   snprintf(buf, sizeof(buf), "%+.2f ORE", oreDelta24h);
    else                           snprintf(buf, sizeof(buf), "%+.4f ORE", oreDelta24h);
  } else {
    oreCol = COL_TEXT_LABEL;
    snprintf(buf, sizeof(buf), "warming...");
  }
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(oreCol, COL_PANEL);
  tft.drawString(buf, cardX + cardW - 12, rowY, 2);
  int valW = tft.textWidth(buf, 2);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("24H", cardX + cardW - 12 - valW - 8, rowY, 2);
}

void drawPriceScreen() {
  drawHeader("ORE PRICE");

  int contentY = HEADER_H + 4;
  int contentH = tft.height() - HEADER_H - FOOTER_H - 6;
  int cardX = 6, cardW = tft.width() - 12;

  drawCard(cardX, contentY, cardW, contentH, COL_GOLD);

  if (!price.valid) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("Loading price...", cardX + cardW / 2, contentY + contentH / 2, 4);
    return;
  }

  char buf[32];

  // USD label
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("USD", cardX + 12, contentY + 10, 2);

  // Big numeric USD price - use font 4 (full glyph) for "$", font 6 (large numeric) for digits.
  snprintf(buf, sizeof(buf), "%.2f", price.oreUsd);

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  int valY = contentY + 36;
  tft.drawString("$", cardX + 12, valY - 4, 4);
  int dollarW = tft.textWidth("$", 4);
  tft.drawString(buf, cardX + 12 + dollarW + 2, valY, 6);

  // 24h trend arrow + percent (right side of big price)
  int chY = contentY + 36;
  int rightX = cardX + cardW - 12;
  uint16_t chCol = price.change24h >= 0 ? COL_GREEN : COL_RED;
  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(chCol, COL_PANEL);
  snprintf(buf, sizeof(buf), "%+.2f%%", price.change24h);
  tft.drawString(buf, rightX, chY, 4);
  int chW = tft.textWidth(buf, 4);
  drawTrendArrow(rightX - chW - 10, chY, 6, price.change24h >= 0, chCol);
  // "24h" label above
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("24H", rightX, contentY + 10, 2);

  // Divider
  int divY = contentY + 70;
  tft.drawFastHLine(cardX + 16, divY, cardW - 32, COL_DIVIDER);

  // SOL ratio bottom row
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("ORE / SOL", cardX + 12, divY + 16, 2);

  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(COL_CYAN, COL_PANEL);
  if (price.solUsd > 0) {
    snprintf(buf, sizeof(buf), "%.6f", price.oreUsd / price.solUsd);
  } else {
    snprintf(buf, sizeof(buf), "...");
  }
  tft.drawString(buf, cardX + cardW - 12, divY + 16, 4);

  // SOL/USD reference small
  if (price.solUsd > 0) {
    tft.setTextDatum(BR_DATUM);
    tft.setTextColor(COL_TEXT_LABEL, COL_PANEL);
    snprintf(buf, sizeof(buf), "SOL  $%.2f", price.solUsd);
    tft.drawString(buf, cardX + cardW - 12, contentY + contentH - 5, 1);
  }
}

void drawCurrentMotherlodeScreen() {
  drawHeader("CURRENT MOTHERLODE");

  int contentY = HEADER_H + 4;
  int contentH = tft.height() - HEADER_H - FOOTER_H - 6;
  int cardX = 6, cardW = tft.width() - 12;

  drawCard(cardX, contentY, cardW, contentH, COL_GOLD);

  if (!treasury.valid) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("Loading...", cardX + cardW / 2, contentY + contentH / 2, 4);
    return;
  }

  char buf[40];

  // Diamond accent top-right
  drawOreLogo(cardX + cardW - 18, contentY + 14, 5, COL_GOLD, COL_GOLD);

  // Big golden ORE value, centered, with " ORE" suffix in smaller font
  if      (treasury.motherlodeOre >= 1000.0) snprintf(buf, sizeof(buf), "%.0f", treasury.motherlodeOre);
  else if (treasury.motherlodeOre >= 100.0)  snprintf(buf, sizeof(buf), "%.1f", treasury.motherlodeOre);
  else if (treasury.motherlodeOre >= 10.0)   snprintf(buf, sizeof(buf), "%.2f", treasury.motherlodeOre);
  else                                       snprintf(buf, sizeof(buf), "%.3f", treasury.motherlodeOre);

  int numW = tft.textWidth(buf, 6);
  int sufW = tft.textWidth(" ORE", 4);
  int totalW = numW + sufW;
  int xL = cardX + (cardW - totalW) / 2;
  int valY = contentY + 48;

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  tft.drawString(buf, xL, valY, 6);
  tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
  tft.drawString(" ORE", xL + numW, valY + 4, 4);

  // Divider
  tft.drawFastHLine(cardX + 18, contentY + 78, cardW - 36, COL_DIVIDER);

  // USD row: label left, value right, both top-anchored on same y so font 4
  // sits fully inside the card (top + 26 must stay ≤ contentH).
  int usdY = contentY + 86;

  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("USD VALUE", cardX + 12, usdY + 4, 2);

  if (price.valid && price.oreUsd > 0) {
    double usd = treasury.motherlodeOre * price.oreUsd;
    if (usd >= 1000.0) {
      long whole = (long)usd;
      int dec = (int)((usd - whole) * 100.0 + 0.5);
      if (dec >= 100) { whole += 1; dec -= 100; }
      if (whole >= 1000000) {
        snprintf(buf, sizeof(buf), "$%ld,%03ld,%03ld.%02d",
                 whole / 1000000, (whole / 1000) % 1000, whole % 1000, dec);
      } else {
        snprintf(buf, sizeof(buf), "$%ld,%03ld.%02d", whole / 1000, whole % 1000, dec);
      }
    } else {
      snprintf(buf, sizeof(buf), "$%.2f", usd);
    }
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(COL_GREEN, COL_PANEL);
    tft.drawString(buf, cardX + cardW - 12, usdY, 4);
  } else {
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("...", cardX + cardW - 12, usdY, 4);
  }
}

void drawHighlightScreen(const char* title, const WinHighlight& h, uint16_t accent) {
  drawHeader(title);

  int contentY = HEADER_H + 4;
  int contentH = tft.height() - HEADER_H - FOOTER_H - 6;
  int cardX = 6, cardW = tft.width() - 12;

  drawCard(cardX, contentY, cardW, contentH, accent);

  tft.setTextDatum(MC_DATUM);

  if (!h.searched) {
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("Searching...", cardX + cardW / 2, contentY + contentH / 2, 4);
    return;
  }
  if (!h.found) {
    // Diamond watermark (faded)
    uint16_t wmFill = tft.alphaBlend(80, COL_TEXT, COL_PANEL);
    drawOreLogo(cardX + 38, contentY + contentH / 2, 18, wmFill, wmFill);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT_DIM, COL_PANEL);
    tft.drawString("None found", cardX + cardW / 2 + 30,
                   contentY + contentH / 2 - 12, 4);
    char buf[40];
    if (h.httpCode != 200)      snprintf(buf, sizeof(buf), "HTTP %d", h.httpCode);
    else if (!h.parseOk)        snprintf(buf, sizeof(buf), "Parse: %s", h.parseErr);
    else                        snprintf(buf, sizeof(buf), "0/%d rows", h.totalRows);
    tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
    tft.drawString(buf, cardX + cardW / 2 + 30,
                   contentY + contentH / 2 + 14, 2);
    return;
  }

  // Decorative big diamond on the left side of the card.
  drawOreLogo(cardX + 36, contentY + contentH / 2, 24, COL_TEXT, COL_TEXT);

  // Right column content
  int colX = cardX + 80;

  // Multi-wallet win (motherlode aggregate): note how many tracked wallets won
  // this same round, since the ORE shown is summed across them.
  if (h.winnerCount > 1) {
    char wbuf[20];
    snprintf(wbuf, sizeof(wbuf), "x%d wallets", h.winnerCount);
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(COL_GOLD, COL_PANEL);
    tft.drawString(wbuf, cardX + cardW - 12, contentY + 10, 2);
  }

  // Heading "ORE EARNED"
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("ORE EARNED", colX, contentY + 10, 2);

  // Big amount value (font 4 supports '+' and '.')
  char buf[32];
  if (h.oreEarned >= 100.0)    snprintf(buf, sizeof(buf), "+%.1f", h.oreEarned);
  else if (h.oreEarned >= 1.0) snprintf(buf, sizeof(buf), "+%.2f", h.oreEarned);
  else                         snprintf(buf, sizeof(buf), "+%.4f", h.oreEarned);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(accent, COL_PANEL);
  tft.drawString(buf, colX, contentY + 28, 6);

  // Divider
  int divY = contentY + 72;
  tft.drawFastHLine(colX, divY, cardW - (colX - cardX) - 12, COL_DIVIDER);

  // Round + ago row
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("ROUND", colX, divY + 6, 1);
  tft.setTextColor(COL_CYAN, COL_PANEL);
  snprintf(buf, sizeof(buf), "#%ld", h.roundId);
  tft.drawString(buf, colX, divY + 16, 4);

  // Ago bottom-right of card
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("AGO", cardX + cardW - 12, divY + 6, 1);
  tft.setTextColor(COL_TEXT, COL_PANEL);
  String ago = formatTimeAgo(h.roundsAgo);
  tft.drawString(ago.c_str(), cardX + cardW - 12, divY + 16, 4);
}

// ============================================================
// ---------- Persisted config (NVS) --------------------------
// ============================================================

static const char* PREFS_NS = "ore-display";

// Split the stored newline-separated address blob into wallets[]. A legacy
// single-address value (no newline) parses to one wallet, so old configs still
// work without a re-provision.
static void parseWallets(const String& joined) {
  walletCount = 0;
  int start = 0;
  int len = joined.length();
  while (start <= len && walletCount < MAX_WALLETS) {
    int nl = joined.indexOf('\n', start);
    if (nl < 0) nl = len;
    String line = joined.substring(start, nl);
    line.trim();
    if (line.length() >= 32) {   // Solana base58 addresses are 32-44 chars
      wallets[walletCount].address = line;
      walletCount++;
    }
    start = nl + 1;
  }
}

void loadConfig() {
  prefs.begin(PREFS_NS, true);
  cfg.ssid     = prefs.getString("ssid", "");
  cfg.password = prefs.getString("password", "");
  cfg.wallet   = prefs.getString("wallet", "");
  cfg.rotation = prefs.getUChar("rotation", 1);
  prefs.end();
  parseWallets(cfg.wallet);
  cfg.valid = cfg.ssid.length() > 0 && walletCount > 0;
  if (cfg.rotation != 1 && cfg.rotation != 3) cfg.rotation = 1;
}

void saveConfig(const String& ssid, const String& pw, const String& wallet) {
  prefs.begin(PREFS_NS, false);
  prefs.putString("ssid", ssid);
  prefs.putString("password", pw);
  prefs.putString("wallet", wallet);
  prefs.end();
}

void saveRotation(uint8_t rot) {
  prefs.begin(PREFS_NS, false);
  prefs.putUChar("rotation", rot);
  prefs.end();
}

// Full wipe — removes Wi-Fi, wallets and rotation. Used by the portal's
// "Clear saved Wi-Fi" button to start completely fresh.
void clearConfig() {
  prefs.begin(PREFS_NS, false);
  prefs.clear();
  prefs.end();
}

// Soft reset — drop only the wallet list, keep Wi-Fi credentials (and rotation).
// On reboot the device has no wallets, so it re-enters the setup portal, but the
// saved SSID/password are pre-filled so you don't have to retype them.
void clearWalletsKeepWifi() {
  prefs.begin(PREFS_NS, false);
  prefs.remove("wallet");
  prefs.end();
}

void performReset() {
  clearWalletsKeepWifi();
  tft.fillScreen(COL_BG);
  int cx = tft.width() / 2;
  int cy = tft.height() / 2;
  drawOreLogo(cx, cy - 22, 22, COL_RED, COL_RED);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_RED, COL_BG);
  tft.drawString("RESET", cx, cy + 18, 4);
  tft.setTextColor(COL_TEXT_DIM, COL_BG);
  tft.drawString("Wi-Fi kept - re-opening setup", cx, cy + 46, 2);
  delay(1200);
  ESP.restart();
}

// ============================================================
// ---------- Captive portal (AP-mode provisioning) -----------
// ============================================================

static const char PORTAL_HEAD[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ORE Display Setup</title>
<style>
  body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
         background: #0b0f15; color: #eee; margin: 0; padding: 24px; }
  h1 { color: #ffce5e; margin: 0 0 4px 0; font-size: 22px; }
  p.sub { color: #888; margin: 0 0 20px 0; font-size: 13px; }
  form { max-width: 420px; }
  label { display: block; margin-top: 14px; color: #aaa; font-size: 13px; }
  input, textarea { width: 100%; padding: 10px; background: #1a2030; border: 1px solid #2a3245;
          color: #fff; border-radius: 6px; font-size: 16px; box-sizing: border-box;
          font-family: inherit; resize: vertical; }
  input:focus, textarea:focus { outline: none; border-color: #ffce5e; }
  small { color: #777; font-size: 12px; }
  button { margin-top: 22px; width: 100%; padding: 13px; background: #ffce5e;
           color: #000; border: 0; border-radius: 6px; font-size: 16px; font-weight: 600;
           cursor: pointer; }
  button:active { background: #f0b840; }
  button.danger { margin-top: 10px; background: #1a2030; color: #ff7a7a; border: 1px solid #3a2530; }
  button.danger:active { background: #2a1a20; }
</style></head><body>
<h1>ORE Display Setup</h1>
)HTML";

static const char SAVED_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Saved</title>
<style>body{font-family:-apple-system,sans-serif;background:#0b0f15;color:#eee;
padding:24px}h2{color:#5eff8a}</style></head><body>
<h2>Saved</h2><p>Device is restarting and connecting to your WiFi...</p>
</body></html>)HTML";

// Client-side wallet validation: same base58 32-byte check as the firmware, run
// on submit so the user gets instant feedback (and keeps their typed input)
// instead of a server error page. The firmware re-validates regardless. On a
// browser too old for BigInt this script just no-ops and the server catches it.
static const char PORTAL_SCRIPT[] PROGMEM = R"HTML(<script>
(function(){
  var B58="123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
  function valid(a){
    if(a.length<32||a.length>44) return false;
    var n=0n;
    for(var i=0;i<a.length;i++){var k=B58.indexOf(a[i]); if(k<0) return false; n=n*58n+BigInt(k);}
    var hex=n.toString(16); if(hex.length%2) hex="0"+hex;
    var bytes=(n===0n)?0:hex.length/2;
    var z=0; for(var j=0;j<a.length;j++){if(a[j]==="1")z++;else break;}
    return (z+bytes)===32;
  }
  var form=document.querySelector('form[action="/save"]');
  var ta=document.querySelector('textarea[name=wallets]');
  var err=document.getElementById("werr");
  if(!form||!ta||!err) return;
  function show(m){err.textContent=m; err.style.display="block"; ta.style.borderColor="#ff7a7a";}
  form.addEventListener("submit",function(e){
    var lines=ta.value.split("\n"), bad=[], count=0;
    for(var i=0;i<lines.length;i++){
      var L=lines[i].trim(); if(!L) continue; count++;
      if(!valid(L)) bad.push(i+1);
    }
    if(count===0){e.preventDefault();show("Enter at least one wallet address.");return;}
    if(bad.length){e.preventDefault();show("Not a valid Solana address on line"+(bad.length>1?"s ":" ")+bad.join(", ")+".");return;}
    err.style.display="none"; ta.style.borderColor="";
  });
})();
</script>)HTML";

// Minimal escaping for values injected into HTML attributes (e.g. a saved SSID).
static String htmlEscape(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (unsigned int i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '&': o += F("&amp;");  break;
      case '<': o += F("&lt;");   break;
      case '>': o += F("&gt;");   break;
      case '"': o += F("&quot;"); break;
      default:  o += c;
    }
  }
  return o;
}

static void handlePortalRoot() {
  bool haveWifi = cfg.ssid.length() > 0;

  String html;
  html.reserve(2900);
  html += FPSTR(PORTAL_HEAD);
  html += F("<p class=\"sub\">Enter your Wi-Fi and the Solana wallet(s) to track.</p>"
            "<form action=\"/save\" method=\"POST\">"
            "<label>WiFi Network (SSID)</label>"
            "<input name=\"ssid\" required autocomplete=\"off\" value=\"");
  html += htmlEscape(cfg.ssid);            // pre-fill saved SSID (blank on first boot)
  html += F("\">"
            "<label>WiFi Password</label>"
            "<input name=\"password\" type=\"password\" autocomplete=\"off\">");
  if (haveWifi) html += F("<small>Leave blank to keep the saved password.</small>");
  html += F("<label>Solana Wallet Address(es)</label>"
            "<textarea name=\"wallets\" required autocomplete=\"off\" rows=\"4\" placeholder=\"One address per line\"></textarea>"
            "<small>One wallet per line &mdash; up to 20. Stats &amp; portfolio are summed across all of them.</small>"
            "<small id=\"werr\" style=\"display:none;color:#ff7a7a\"></small>"
            "<button type=\"submit\">Save &amp; Connect</button>"
            "</form>");
  // Only offer the Wi-Fi wipe when there's something saved to wipe.
  if (haveWifi) {
    html += F("<form action=\"/clearwifi\" method=\"POST\">"
              "<button type=\"submit\" class=\"danger\">Clear saved Wi-Fi</button>"
              "</form>");
  }
  html += FPSTR(PORTAL_SCRIPT);            // client-side address validation
  html += F("</body></html>");

  portalServer.send(200, "text/html", html);
}

// Authoritative Solana address check: base58-decode and confirm it's exactly a
// 32-byte public key. Catches wrong charset, truncation, and length-correct-but-
// bogus strings — i.e. anything that would later 404 the stats API.
static bool isValidSolanaAddress(const String& s) {
  int len = s.length();
  if (len < 32 || len > 44) return false;
  static const char B58[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

  uint8_t bytes[44];
  int blen = 0;
  for (int i = 0; i < len; i++) {
    char c = s[i];
    if (c == 0) return false;
    const char* p = strchr(B58, c);
    if (p == nullptr) return false;          // not a base58 character
    int carry = (int)(p - B58);
    for (int j = 0; j < blen; j++) {
      carry += (int)bytes[j] * 58;
      bytes[j] = (uint8_t)(carry & 0xFF);
      carry >>= 8;
    }
    while (carry > 0) {
      if (blen >= (int)sizeof(bytes)) return false;   // decodes to >44 bytes -> bogus
      bytes[blen++] = (uint8_t)(carry & 0xFF);
      carry >>= 8;
    }
  }
  int zeros = 0;                              // leading '1's are leading zero bytes
  for (int i = 0; i < len && s[i] == '1'; i++) zeros++;
  return (zeros + blen) == 32;                // a Solana pubkey is exactly 32 bytes
}

static void handlePortalSave() {
  String ssid    = portalServer.arg("ssid");
  String pw      = portalServer.arg("password");   // NB: not trimmed — passwords may have spaces
  String wallets = portalServer.arg("wallets");
  ssid.trim();

  // Split the textarea blob into lines, validate each, and report problems by
  // line number rather than silently dropping a bad address.
  String cleaned;
  String badLines;     // comma-joined 1-based line numbers that failed validation
  int kept = 0;
  int lineNo = 0;
  int start = 0;
  bool tooMany = false;
  while (start <= (int)wallets.length()) {
    int nl = wallets.indexOf('\n', start);
    if (nl < 0) nl = wallets.length();
    String line = wallets.substring(start, nl);   // trim() also strips CRLF '\r'
    line.trim();
    start = nl + 1;
    lineNo++;
    if (line.length() == 0) continue;             // blank lines are fine, just skip
    if (!isValidSolanaAddress(line)) {
      if (badLines.length()) badLines += ", ";
      badLines += lineNo;
      continue;
    }
    if (kept >= MAX_WALLETS) { tooMany = true; break; }
    if (kept > 0) cleaned += '\n';
    cleaned += line;
    kept++;
  }

  if (ssid.length() == 0) {
    portalServer.send(400, "text/plain", "Wi-Fi SSID is required.");
    return;
  }
  if (badLines.length()) {
    portalServer.send(400, "text/plain",
                      "Not a valid Solana address on line(s): " + badLines +
                      ". Fix or remove them and try again.");
    return;
  }
  if (tooMany) {
    portalServer.send(400, "text/plain", "Too many wallets (max " + String(MAX_WALLETS) + ").");
    return;
  }
  if (kept == 0) {
    portalServer.send(400, "text/plain", "Enter at least one Solana wallet address.");
    return;
  }

  // Blank password field keeps the previously saved one (so re-entering setup to
  // change wallets doesn't force you to retype Wi-Fi). Use the "Clear saved Wi-Fi"
  // button to start over.
  if (pw.length() == 0) pw = cfg.password;

  saveConfig(ssid, pw, cleaned);
  portalServer.send_P(200, "text/html", SAVED_HTML);
  delay(1500);
  ESP.restart();
}

// Full Wi-Fi wipe from the setup page, then re-render the (now blank) form.
static void handlePortalClearWifi() {
  clearConfig();
  cfg.ssid = "";
  cfg.password = "";
  cfg.wallet = "";
  walletCount = 0;
  portalServer.sendHeader("Location", "/");
  portalServer.send(303, "text/plain", "");
}

void runProvisioningPortal() {
  WiFi.mode(WIFI_AP);

  uint8_t mac[6];
  WiFi.softAPmacAddress(mac);
  char apSsid[32];
  snprintf(apSsid, sizeof(apSsid), "ORE-Display-%02X%02X", mac[4], mac[5]);

  WiFi.softAP(apSsid);
  delay(100);
  IPAddress ip = WiFi.softAPIP();

  // DNS catch-all so phones surface the captive-portal banner.
  portalDns.start(53, "*", ip);

  portalServer.on("/",          HTTP_GET,  handlePortalRoot);
  portalServer.on("/save",      HTTP_POST, handlePortalSave);
  portalServer.on("/clearwifi", HTTP_POST, handlePortalClearWifi);
  portalServer.onNotFound(handlePortalRoot);
  portalServer.begin();

  drawProvisioningScreen(apSsid, ip);

  // Stay here until /save restarts us, or the user holds both buttons to
  // re-arm (already in clean state, so this is mostly a no-op).
  while (true) {
    portalDns.processNextRequest();
    portalServer.handleClient();
    delay(2);
  }
}

void drawProvisioningScreen(const char* apSsid, IPAddress ip) {
  tft.fillScreen(COL_BG);
  int cx = tft.width() / 2;

  drawOreLogo(cx, 24, 14, COL_GOLD, COL_GOLD);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.drawString("SETUP MODE", cx, 50, 4);
  drawGradLine(cx - 80, 66, 160, COL_BG, COL_GOLD);

  int cw = tft.width() - 16;
  int cy = 78;
  int ch = tft.height() - cy - 6;
  drawCard(8, cy, cw, ch, COL_CYAN);

  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("Connect phone to WiFi:", cx, cy + 8, 2);
  tft.setTextColor(COL_GOLD, COL_PANEL);
  tft.drawString(apSsid, cx, cy + 26, 4);

  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("Then open in browser:", cx, cy + 54, 2);
  tft.setTextColor(COL_CYAN, COL_PANEL);
  tft.drawString(ip.toString().c_str(), cx, cy + 72, 4);
}

// ============================================================
// ---------- Factory-reset countdown overlay -----------------
// ============================================================

// Hint pill shown mid-hold so the user knows which action a release will fire.
//   hint == 1 → rotate (cyan)
//   hint == 2 → toggle display (amber)
void drawHoldHint(int hint) {
  const char* text = (hint == 1) ? "Release to rotate"
                                 : "Release to toggle display";
  uint16_t accent = (hint == 1) ? COL_CYAN : COL_AMBER;

  int padX = 18;
  int textW = tft.textWidth(text, 2);
  int boxW = textW + padX * 2;
  int boxH = 30;
  int bx = (tft.width() - boxW) / 2;
  int by = (tft.height() - boxH) / 2;

  tft.fillRoundRect(bx, by, boxW, boxH, boxH / 2, COL_PANEL);
  tft.drawRoundRect(bx, by, boxW, boxH, boxH / 2, accent);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(accent, COL_PANEL);
  tft.drawString(text, bx + boxW / 2, by + boxH / 2 + 1, 2);
}

void drawResetCountdown(int secs) {
  int cw = 200, ch = 110;
  int cx = (tft.width() - cw) / 2;
  int cy = (tft.height() - ch) / 2;

  drawCard(cx, cy, cw, ch, COL_RED);

  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(COL_RED, COL_PANEL);
  tft.drawString("RESET (keeps Wi-Fi)", cx + cw / 2, cy + 8, 2);

  char buf[8];
  snprintf(buf, sizeof(buf), "%d", secs);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_TEXT, COL_PANEL);
  tft.drawString(buf, cx + cw / 2, cy + ch / 2 + 2, 7);

  tft.setTextDatum(BC_DATUM);
  tft.setTextColor(COL_TEXT_MUTED, COL_PANEL);
  tft.drawString("Release to cancel", cx + cw / 2, cy + ch - 6, 1);
}
