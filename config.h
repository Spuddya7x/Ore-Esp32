#pragma once

// Build-time configuration. User-facing values (WiFi credentials, wallet
// address) are NOT here — they're provisioned at runtime via the captive
// portal and persisted in NVS. To re-enter the portal, hold both buttons
// for RESET_HOLD_MS to wipe stored data.

// ---------- Polling intervals (ms) ----------
#define POLL_STATS_MS   30000UL     // miner stats every 30s
#define POLL_ROUND_MS   15000UL     // latest round every 15s
#define POLL_PRICE_MS   300000UL    // ORE price every 5min
#define POLL_HIGHLIGHTS_MS 600000UL  // motherlode/top-miner every 10min
#define POLL_TREASURY_MS   60000UL   // current motherlode pool every 60s
#define HL_ML_ROUND_LIMIT  10        // motherlode lookback (kept small: ~25 rows/round payload)
#define HL_TM_ROUND_LIMIT  300       // top-miner lookback (rarer per-user event)

#define ORE_ROUND_SECONDS  80        // round duration for "AGO" calculation

// ---------- Hardware (LilyGo T-Display-S3 / NerdMiner V2) ----------
#define BTN_LEFT_PIN    0     // BOOT button
#define BTN_RIGHT_PIN   14    // user button
#define BACKLIGHT_PIN   38

// ---------- ORE token mint ----------
#define ORE_MINT        "oreoU2P8bN6jkk3jbaiVxYnG1dCXcYxwhwyK9jSybcp"

// ---------- Factory reset ----------
// Hold both buttons simultaneously for this many ms to wipe saved WiFi /
// wallet and re-enter captive-portal setup mode.
#define RESET_HOLD_MS   5000UL

// ---------- Top-button (BTN_RIGHT_PIN) gestures ----------
// Action fires on release, based on hold duration:
//   < 1s   -> next page
//   1..3s  -> rotate display 180°
//   >= 3s  -> toggle backlight on/off
// During the hold a hint overlay shows which action will fire.
#define ROTATE_HOLD_MS   1000UL
#define DISPLAY_HOLD_MS  3000UL
