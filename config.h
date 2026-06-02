#pragma once

// Build-time configuration. User-facing values (WiFi credentials, wallet
// address) are NOT here — they're provisioned at runtime via the captive
// portal and persisted in NVS. To re-enter the portal, hold both buttons
// for RESET_HOLD_MS to wipe stored data.

// ---------- Wallets ----------
// Maximum number of Solana wallets that can be tracked simultaneously. Per-wallet
// state is tiny (~280 B), so this is bounded by polling time, not RAM. Wallets are
// polled round-robin (one per tick) so the UI never freezes on a burst of fetches.
#define MAX_WALLETS     20

// ---------- Polling intervals (ms) ----------
#define POLL_STATS_MS   30000UL     // min interval between re-polls of the SAME wallet
#define POLL_ROUND_MS   15000UL     // latest round every 15s
#define POLL_PRICE_MS   300000UL    // ORE price every 5min
#define POLL_HIGHLIGHTS_MS 600000UL  // min interval between highlight re-polls of the SAME wallet
#define POLL_TREASURY_MS   60000UL   // current motherlode pool every 60s

// Round-robin scheduler cadence: at most one wallet network op fires per tick, so a
// single ~1s fetch is the worst-case UI hitch regardless of how many wallets exist.
#define STATS_TICK_MS   3000UL       // advance the stats round-robin every 3s
#define HL_TICK_MS      5000UL       // advance the highlights round-robin every 5s

#define HL_ML_ROUND_LIMIT  10        // motherlode lookback (motherlode_only filters server-side)
#define HL_TM_ROUND_LIMIT  30        // top-miner steady-state lookback (~40min @ 80s/round; covers
                                     // the 10-min poll gap with margin since wins are remembered)
#define HL_TM_SEED_LIMIT   300       // deeper one-time scan per wallet at boot (~6.7h) to seed an
                                     // existing win before switching to the cheap incremental window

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
