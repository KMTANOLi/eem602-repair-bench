// ============================================================================
//  secrets.h  -  private settings. Copy this file to secrets.h and fill it in.
//  secrets.h is listed in .gitignore, so it is never uploaded to GitHub.
// ============================================================================
#pragma once

#define WIFI_SSID    "YOUR_WIFI_NAME"        // 2.4 GHz only
#define WIFI_PASS    "YOUR_WIFI_PASSWORD"

// Secret topic root: the bench, worker and dashboard must all use the same one.
// Long and random, so nobody finds your bench on the public broker.
#define TOPIC_BASE   "kmbench/CHANGE-ME-random"

// Access code: needed on the dashboard to START, ACK or change settings.
// STOP and safety trips never need it.
#define ACCESS_CODE  "CHANGE-ME"

// Phone alerts: subscribe to exactly this name in the ntfy app.
#define NTFY_TOPIC   "khuram-bench-CHANGE-ME"
