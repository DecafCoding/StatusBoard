// Claude Code session status board for the Guition JC4827W543.
//
// Claude Code hooks on each machine POST their raw hook JSON to
//   http://<board>/hook?host=<machine name>&t=<unix time in ms>
// Hooks run async, so events can arrive out of order; events older than the session's last one are ignored.
// The board reads session_id, cwd and hook_event_name from the body, and the display name from the
// X-Session-Name header (sent by statusboard-hook.sh). It keeps one row per session.
// Rows that need you sort to the top, oldest first. The left bar shows the state:
// orange = needs you, yellow = waiting, green = working, grey = working but no events for 15 min (stale).
// Thin green bars to its right count running sub-agents (up to 3). While any run, a Stop keeps the row green.
//
// Touch:
//   Tap a row, then "Hide", to hide it. A hidden row comes back by itself when its state changes.
//   Tap the empty area below the rows to see hidden sessions; tap one to show it again, or "Clear" to delete them all.
//   Hidden sessions are also deleted when the board restarts.
//   Tap the header bar to step the backlight brightness (100 / 60 / 30 / 10 %); the level is saved.
//   Hold the header bar for 3 seconds to forget the saved Wi-Fi login and restart into setup.
//   Hold anywhere else for 5 seconds to flip the colors and the touch direction; the choice is saved.
//   Some boards start with inverted colors and upside-down touch even with the same code.
//
// Wi-Fi setup: with no saved login, the board opens the hotspot "StatusBoard-Setup".
// Join it from a phone and pick your network; the login is saved in flash.
//
// Build with PartitionScheme=huge_app: the app is too big for the default 1.2 MB app partition.
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>  // only for its fonts; must come before Arduino_GFX_Library.h
#include <Arduino_GFX_Library.h>
#include <TAMC_GT911.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <time.h>
#include <vector>
#include <algorithm>

#define SETUP_AP "StatusBoard-Setup"
const uint32_t RESET_HOLD_MS = 3000;
const uint32_t FLIP_HOLD_MS = 5000;
const char *SAVE_FILE = "/sessions.json";  // session list, so it survives a restart
const uint32_t SAVE_EVERY_MS = 5000;       // at most one flash write per 5 s
const uint32_t MODAL_TIMEOUT_MS = 8000;    // a box closes by itself after this long

#define GFX_BL 1
#define TOUCH_SDA 8
#define TOUCH_SCL 4
#define TOUCH_INT 3
#define TOUCH_RST 38

const int SCREEN_W = 480, SCREEN_H = 272;
const int HEADER_H = 20;
const int ROW_H = 34;
const int MAX_ROWS = 7;  // (272 - HEADER_H) / ROW_H

// U8g2 Helvetica fonts; the number is the pixel height. Text is drawn with its baseline at the cursor y.
typedef const uint8_t *Font;
const Font SMALL = u8g2_font_helvR10_tr;
const Font MEDIUM = u8g2_font_helvR14_tr;
const Font BOLD = u8g2_font_helvB14_tr;
const uint16_t HEADER_BG = RGB565_LIGHTGREY;
const uint16_t ROW_ALT_BG = 0x18E3;
const uint16_t BOX_BG = 0x2945;

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    45 /* cs */, 47 /* sck */, 21 /* d0 */, 48 /* d1 */, 40 /* d2 */, 39 /* d3 */);
Arduino_GFX *gfx = new Arduino_NV3041A(bus, GFX_NOT_DEFINED /* RST */, 0 /* rotation */, false /* IPS: true inverts colors on this panel */);
TAMC_GT911 touch = TAMC_GT911(TOUCH_SDA, TOUCH_SCL, TOUCH_INT, TOUCH_RST, SCREEN_W, SCREEN_H);
WebServer server(80);

// Screen area for boxes, buttons and tap tests. Defined up here because the Arduino
// builder puts function declarations above the first function, so types must come first.
struct Rect {
  int x, y, w, h;
  bool hit(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

enum State { NEEDS_YOU, WAITING, WORKING };  // order = sort priority

struct Session {
  String id;
  String host;
  String project;  // display name (session title, repo or folder)
  State state;
  uint32_t since;  // Unix time (s, from NTP) when the state last changed
  uint64_t lastT;  // sender timestamp of the newest event seen
  bool hidden;     // hidden by the user; cleared when the state changes
  std::vector<String> agents;  // agent_ids of running sub-agents (not saved to flash)
};

std::vector<Session> sessions;  // kept sorted
bool dirty = true;
bool needSave = false;  // sessions changed since the last flash write
uint32_t lastSave = 0;
uint32_t lastDraw = 0;
bool wasTouched = false;
uint32_t headerHoldStart = 0;  // millis() when a press on the header began, 0 if none

// Backlight levels (PWM duty out of 255) stepped by a header tap. The chosen index is kept in NVS.
const uint8_t BRIGHTNESS[] = {255, 153, 77, 26};  // 100, 60, 30, 10 %
const int BRIGHTNESS_COUNT = sizeof(BRIGHTNESS);
int brightnessIndex = 0;
Preferences prefs;
bool flipped = false;     // inverted colors and touch; saved in prefs as "flip"
uint32_t touchStart = 0;  // millis() when the current touch began, 0 after a flip

enum Modal { NO_MODAL, CONFIRM_HIDE, UNHIDE_LIST };
Modal modal = NO_MODAL;
std::vector<String> modalIds;  // CONFIRM_HIDE: the one session; UNHIDE_LIST: the rows shown, in order
uint32_t modalOpenedAt = 0;

// ---------- Sessions ----------

// Maps a hook event to a state. Returns false for events we ignore.
// A Stop while sub-agents still run keeps the session working.
bool stateFor(const String &ev, bool agentsRunning, State &out) {
  if (ev == "UserPromptSubmit" || ev == "PostToolUse" || ev == "SubagentStart") { out = WORKING; return true; }
  if (ev == "Notification") { out = NEEDS_YOU; return true; }
  if (ev == "Stop") { out = agentsRunning ? WORKING : WAITING; return true; }
  if (ev == "SessionStart") { out = WAITING; return true; }
  return false;
}

const char *stateLabel(State s) {
  switch (s) {
    case NEEDS_YOU: return "NEEDS YOU";
    case WAITING: return "waiting";
    default: return "working";
  }
}

uint16_t stateColor(State s) {
  switch (s) {
    case NEEDS_YOU: return RGB565_ORANGE;
    case WAITING: return RGB565_YELLOW;
    default: return RGB565_GREEN;
  }
}

// Last folder name of a Windows or Linux path.
String projectName(const String &cwd) {
  int i = max(cwd.lastIndexOf('/'), cwd.lastIndexOf('\\'));
  return i >= 0 ? cwd.substring(i + 1) : cwd;
}

uint32_t now() { return (uint32_t)time(nullptr); }
bool clockSynced() { return now() > 1700000000; }

// When an event happened, in Unix seconds. Uses the sender's timestamp, so it is right
// even before the board's own clock has synced.
uint32_t eventTime(uint64_t tMs) { return tMs ? (uint32_t)(tMs / 1000) : now(); }

// A "working" session with no event for this long has probably lost its Stop event.
const uint32_t STALE_AFTER_S = 15 * 60;

bool isStale(const Session &s) {
  return s.state == WORKING && clockSynced() && now() > eventTime(s.lastT) + STALE_AFTER_S;
}

// Color and label as shown on screen: a stale working session is grey.
uint16_t displayColor(const Session &s) { return isStale(s) ? RGB565_DARKGREY : stateColor(s.state); }
const char *displayLabel(const Session &s) { return isStale(s) ? "stale? (no events for 15m)" : stateLabel(s.state); }

String age(uint32_t since) {
  if (!clockSynced() || now() < since) return "?";
  uint32_t s = now() - since;
  if (s < 60) return String(s) + "s";
  if (s < 3600) return String(s / 60) + "m";
  return String(s / 3600) + "h";
}

void sortSessions() {
  std::stable_sort(sessions.begin(), sessions.end(), [](const Session &a, const Session &b) {
    if (a.state != b.state) return a.state < b.state;
    return a.since < b.since;  // oldest first
  });
}

Session *findSession(const String &id) {
  for (Session &s : sessions)
    if (s.id == id) return &s;
  return nullptr;
}

// Sessions with the given hidden flag, in sorted order.
std::vector<Session *> sessionsWhere(bool hidden) {
  std::vector<Session *> out;
  for (Session &s : sessions)
    if (s.hidden == hidden) out.push_back(&s);
  return out;
}

// Writes the session list to flash. lastT-only updates do not trigger a save, to spare the flash.
void saveSessions() {
  JsonDocument doc;
  for (const Session &s : sessions) {
    JsonObject o = doc.add<JsonObject>();
    o["id"] = s.id;
    o["host"] = s.host;
    o["project"] = s.project;
    o["state"] = (int)s.state;
    o["since"] = s.since;
    o["lastT"] = s.lastT;
    o["hidden"] = s.hidden;
  }
  File f = LittleFS.open(SAVE_FILE, "w");
  if (f) {
    serializeJson(doc, f);
    f.close();
  }
  needSave = false;
  lastSave = millis();
}

void loadSessions() {
  File f = LittleFS.open(SAVE_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return;
  // Hidden sessions are dropped at boot; the next save removes them from flash too.
  for (JsonObject o : doc.as<JsonArray>()) {
    if (o["hidden"] | false) {
      needSave = true;
      continue;
    }
    sessions.push_back({o["id"].as<String>(), o["host"].as<String>(), o["project"].as<String>(),
                        (State)o["state"].as<int>(), o["since"].as<uint32_t>(), o["lastT"].as<uint64_t>(),
                        o["hidden"] | false});
  }
  sortSessions();
}

void markChanged() {
  sortSessions();
  dirty = true;
  needSave = true;
}

// Records a running sub-agent once, even if its start event comes twice.
void addAgent(Session &s, const String &agent) {
  if (std::find(s.agents.begin(), s.agents.end(), agent) != s.agents.end()) return;
  s.agents.push_back(agent);
  dirty = true;
}

void handleHook() {
  JsonDocument filter;
  filter["session_id"] = true;
  filter["cwd"] = true;
  filter["hook_event_name"] = true;
  filter["agent_id"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"), DeserializationOption::Filter(filter))) {
    server.send(400, "text/plain", "bad json");
    return;
  }
  String id = doc["session_id"] | "";
  String ev = doc["hook_event_name"] | "";
  String cwd = doc["cwd"] | "";
  // Display name from the hook script; older hooks send none, so fall back to the last folder.
  String name = server.header("X-Session-Name");
  name.trim();
  if (name.isEmpty()) name = projectName(cwd);
  if (id.isEmpty()) {
    server.send(400, "text/plain", "no session_id");
    return;
  }
  Serial.printf("%s %s %s\n", server.arg("host").c_str(), ev.c_str(), cwd.c_str());

  uint64_t t = strtoull(server.arg("t").c_str(), nullptr, 10);
  auto it = std::find_if(sessions.begin(), sessions.end(), [&](const Session &s) { return s.id == id; });
  if (it != sessions.end() && isStale(*it)) {
    it->agents.clear();  // a SubagentStop was probably lost
    dirty = true;        // a new event ends the grey stale look, even when the state stays the same
  }

  // Sub-agent tracking does not depend on event order, so it runs before the out-of-order check.
  // SubagentStop changes no state; SubagentStart also sets the session working (below).
  String agent = doc["agent_id"] | "";
  if (ev == "SubagentStop") {
    if (it != sessions.end()) {
      auto a = std::find(it->agents.begin(), it->agents.end(), agent);
      if (a != it->agents.end()) {
        it->agents.erase(a);
        dirty = true;
      }
    }
    server.send(200, "text/plain", "ok");
    return;
  }
  if (ev == "SubagentStart" && it != sessions.end()) addAgent(*it, agent);
  if (it != sessions.end() && t < it->lastT) {
    server.send(200, "text/plain", "stale");
    return;
  }

  State st;
  if (ev == "SessionEnd") {
    if (it != sessions.end()) {
      sessions.erase(it);
      markChanged();
    }
  } else if (stateFor(ev, it != sessions.end() && !it->agents.empty(), st)) {
    if (it == sessions.end()) {
      sessions.push_back({id, server.arg("host"), name, st, eventTime(t), t, false, {}});
      markChanged();
    } else {
      it->lastT = t;
      if (it->project != name) {  // a title appeared, or the session was renamed
        it->project = name;
        markChanged();
      }
      if (it->state != st) {
        it->state = st;
        it->since = eventTime(t);
        it->hidden = false;  // a hidden session shows again when its state changes
        markChanged();
      }
    }
    // A sub-agent of a session the board had not seen yet: the row exists only now.
    if (ev == "SubagentStart") addAgent(*findSession(id), agent);
  }
  server.send(200, "text/plain", "ok");
}

// ---------- Drawing helpers ----------

int textWidth(const String &s, Font font) {
  gfx->setFont(font);
  int16_t x1, y1;
  uint16_t w, h;
  gfx->getTextBounds(s.c_str(), 0, 0, &x1, &y1, &w, &h);
  return w;
}

// Cuts s down (adding "...") until it fits in maxW pixels.
String fit(String s, Font font, int maxW) {
  if (textWidth(s, font) <= maxW) return s;
  while (s.length() > 1 && textWidth(s + "...", font) > maxW) s.remove(s.length() - 1);
  return s + "...";
}

// Draws text with its baseline at y. align: 0 = left at x, 1 = right edge at x, 2 = centered on x.
void text(const String &s, int x, int y, Font font, uint16_t color, int align = 0) {
  gfx->setFont(font);
  gfx->setTextColor(color);
  if (align == 1) x -= textWidth(s, font);
  if (align == 2) x -= textWidth(s, font) / 2;
  gfx->setCursor(x, y);
  gfx->print(s);
}

void drawButton(const Rect &r, const char *label, uint16_t bg, uint16_t fg) {
  gfx->fillRoundRect(r.x, r.y, r.w, r.h, 6, bg);
  text(label, r.x + r.w / 2, r.y + r.h / 2 + 7, BOLD, fg, 2);
}

void drawBox(const Rect &r) {
  gfx->fillRoundRect(r.x, r.y, r.w, r.h, 8, BOX_BG);
  gfx->drawRoundRect(r.x, r.y, r.w, r.h, 8, RGB565_WHITE);
}

// Prints lines of text on a cleared screen.
void showMessage(std::initializer_list<const char *> lines) {
  gfx->fillScreen(RGB565_BLACK);
  int y = 44;
  for (const char *l : lines) {
    text(l, 16, y, MEDIUM, RGB565_WHITE);
    y += 26;
  }
}

// ---------- List screen ----------

void drawHeader() {
  gfx->fillRect(0, 0, SCREEN_W, HEADER_H, HEADER_BG);
  text("Claude sessions", 8, 15, SMALL, RGB565_BLACK);
  String net = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() + "   statusboard.local" : String("no wifi");
  text(net, SCREEN_W - 8, 15, SMALL, RGB565_BLACK, 1);
}

void drawRow(int row, const Session &s) {
  int y = HEADER_H + row * ROW_H;
  uint16_t c = displayColor(s);
  gfx->fillRect(0, y, SCREEN_W, ROW_H, row % 2 ? ROW_ALT_BG : RGB565_BLACK);
  gfx->fillRect(0, y + 1, 8, ROW_H - 2, c);
  // One thin green bar per running sub-agent (up to 3), each after a 1 px black gap.
  int bars = isStale(s) ? 0 : min((int)s.agents.size(), 3);
  for (int i = 0; i < bars; i++) {
    gfx->fillRect(8 + i * 3, y + 1, 1, ROW_H - 2, RGB565_BLACK);
    gfx->fillRect(9 + i * 3, y + 1, 2, ROW_H - 2, RGB565_GREEN);
  }

  // Left: session name, centered top to bottom. Right: machine above the time in this state.
  // The state shows only as the color bar.
  text(fit(s.project, MEDIUM, 330), 18, y + 24, MEDIUM, RGB565_WHITE);
  text(s.host, SCREEN_W - 10, y + 15, SMALL, RGB565_LIGHTGREY, 1);
  text(age(s.since), SCREEN_W - 10, y + 29, SMALL, RGB565_LIGHTGREY, 1);
}

// Number of session rows on screen; when there are too many, the last row says "+N more".
int rowsShown(int visibleCount) {
  return visibleCount > MAX_ROWS ? MAX_ROWS - 1 : visibleCount;
}

void draw() {
  drawHeader();
  gfx->fillRect(0, HEADER_H, SCREEN_W, SCREEN_H - HEADER_H, RGB565_BLACK);
  std::vector<Session *> visible = sessionsWhere(false);
  int hiddenCount = sessions.size() - visible.size();
  int shown = rowsShown(visible.size());
  for (int i = 0; i < shown; i++) drawRow(i, *visible[i]);
  if ((int)visible.size() > shown) {
    text("+" + String(visible.size() - shown) + " more", 18, HEADER_H + shown * ROW_H + 22, MEDIUM, RGB565_WHITE);
  }
  if (visible.empty()) text("No sessions", SCREEN_W / 2, 150, MEDIUM, RGB565_DARKGREY, 2);
  if (hiddenCount > 0 && shown < MAX_ROWS) {
    text(String(hiddenCount) + " hidden - tap here to show", SCREEN_W / 2, SCREEN_H - 10, SMALL, RGB565_DARKGREY, 2);
  }
  lastDraw = millis();
  dirty = false;
}

// ---------- Boxes ----------

// "Hide this session?" box.
const Rect HIDE_BOX = {60, 56, 360, 160};
const Rect CANCEL_BTN = {80, 160, 140, 40};
const Rect HIDE_BTN = {260, 160, 140, 40};

void drawConfirmHide(const Session &s) {
  drawBox(HIDE_BOX);
  text("Hide this session?", HIDE_BOX.x + 16, HIDE_BOX.y + 28, BOLD, RGB565_WHITE);
  text(fit(s.project, MEDIUM, HIDE_BOX.w - 32), HIDE_BOX.x + 16, HIDE_BOX.y + 56, MEDIUM, displayColor(s));
  text(s.host + "  -  " + displayLabel(s), HIDE_BOX.x + 16, HIDE_BOX.y + 78, SMALL, RGB565_LIGHTGREY);
  drawButton(CANCEL_BTN, "Cancel", RGB565_LIGHTGREY, RGB565_BLACK);
  drawButton(HIDE_BTN, "Hide", RGB565_RED, RGB565_WHITE);
}

// "Hidden sessions" box: up to 4 hidden sessions, tap one to show it again.
const Rect UNHIDE_BOX = {40, 20, 400, 240};
const int UNHIDE_ROWS = 4;
const int UNHIDE_ROW_Y = UNHIDE_BOX.y + 40;
const int UNHIDE_ROW_H = 34;
const Rect CLOSE_BTN = {UNHIDE_BOX.x + 40, UNHIDE_BOX.y + UNHIDE_BOX.h - 48, 140, 38};
const Rect CLEAR_BTN = {UNHIDE_BOX.x + 220, UNHIDE_BOX.y + UNHIDE_BOX.h - 48, 140, 38};  // deletes all hidden

Rect unhideRow(int i) { return {UNHIDE_BOX.x + 10, UNHIDE_ROW_Y + i * UNHIDE_ROW_H, UNHIDE_BOX.w - 20, UNHIDE_ROW_H - 4}; }

void drawUnhideList() {
  drawBox(UNHIDE_BOX);
  std::vector<Session *> hidden = sessionsWhere(true);
  String title = "Hidden sessions";
  if ((int)hidden.size() > UNHIDE_ROWS) title += " (" + String(hidden.size()) + ")";
  text(title, UNHIDE_BOX.x + 16, UNHIDE_BOX.y + 28, BOLD, RGB565_WHITE);

  modalIds.clear();
  if (hidden.empty()) {
    text("Nothing is hidden.", UNHIDE_BOX.x + UNHIDE_BOX.w / 2, UNHIDE_BOX.y + 110, MEDIUM, RGB565_LIGHTGREY, 2);
  } else {
    text("Tap a session to show it again.", UNHIDE_BOX.x + 16, UNHIDE_BOX.y + UNHIDE_BOX.h - 54, SMALL, RGB565_LIGHTGREY);
  }
  for (int i = 0; i < (int)hidden.size() && i < UNHIDE_ROWS; i++) {
    const Session &s = *hidden[i];
    Rect r = unhideRow(i);
    gfx->fillRoundRect(r.x, r.y, r.w, r.h, 4, RGB565_BLACK);
    gfx->fillRect(r.x, r.y + 2, 6, r.h - 4, displayColor(s));
    text(fit(s.project, MEDIUM, 240), r.x + 14, r.y + 21, MEDIUM, RGB565_WHITE);
    text(s.host, r.x + r.w - 10, r.y + 20, SMALL, RGB565_LIGHTGREY, 1);
    modalIds.push_back(s.id);
  }
  drawButton(CLOSE_BTN, "Close", RGB565_LIGHTGREY, RGB565_BLACK);
  if (!hidden.empty()) drawButton(CLEAR_BTN, "Clear", RGB565_RED, RGB565_WHITE);
}

// Deletes all hidden sessions. One that sends a new event comes back as a new row.
void clearHidden() {
  sessions.erase(std::remove_if(sessions.begin(), sessions.end(), [](const Session &s) { return s.hidden; }),
                 sessions.end());
  markChanged();
}

void openModal(Modal m, const String &id = "") {
  modal = m;
  modalIds.clear();
  modalOpenedAt = millis();
  if (m == CONFIRM_HIDE) {
    modalIds.push_back(id);
    drawConfirmHide(*findSession(id));
  } else {
    drawUnhideList();
  }
}

void closeModal() {
  modal = NO_MODAL;
  modalIds.clear();
  dirty = true;  // redraw the list, which also catches up on changes made while the box was open
}

void setHidden(const String &id, bool hidden) {
  Session *s = findSession(id);
  if (s) {
    s->hidden = hidden;
    markChanged();
  }
}

// ---------- Touch ----------

// Forgets the saved Wi-Fi login and restarts into the setup hotspot.
void resetWifi() {
  showMessage({"Wi-Fi login cleared.", "Restarting into setup..."});
  WiFiManager wm;
  wm.resetSettings();
  delay(1500);
  ESP.restart();
}

void onTap(int x, int y) {
  if (modal == CONFIRM_HIDE) {
    if (HIDE_BTN.hit(x, y)) {
      setHidden(modalIds[0], true);
      closeModal();
    } else if (CANCEL_BTN.hit(x, y) || !HIDE_BOX.hit(x, y)) {
      closeModal();
    }
  } else if (modal == UNHIDE_LIST) {
    for (int i = 0; i < (int)modalIds.size(); i++) {
      if (unhideRow(i).hit(x, y)) {
        setHidden(modalIds[i], false);
        closeModal();
        return;
      }
    }
    if (!modalIds.empty() && CLEAR_BTN.hit(x, y)) {
      clearHidden();
      closeModal();
    } else if (CLOSE_BTN.hit(x, y) || !UNHIDE_BOX.hit(x, y)) {
      closeModal();
    }
  } else {
    std::vector<Session *> visible = sessionsWhere(false);
    int row = (y - HEADER_H) / ROW_H;
    if (row < rowsShown(visible.size())) openModal(CONFIRM_HIDE, visible[row]->id);
    else openModal(UNHIDE_LIST);  // empty area below the rows, or the "+N more" row
  }
}

void applyBrightness() { ledcWrite(GFX_BL, BRIGHTNESS[brightnessIndex]); }

void nextBrightness() {
  brightnessIndex = (brightnessIndex + 1) % BRIGHTNESS_COUNT;
  applyBrightness();
  prefs.putUChar("bright", brightnessIndex);
}

// Sets the color inversion and touch direction together. Some boards need flipped = true.
void applyFlip() {
  gfx->invertDisplay(flipped);
  touch.setRotation(flipped ? ROTATION_INVERTED : ROTATION_NORMAL);
}

void toggleFlip() {
  flipped = !flipped;
  applyFlip();
  prefs.putBool("flip", flipped);
  if (modal != NO_MODAL) closeModal();  // the touch that started the hold may have opened a box
  dirty = true;
}

void checkTouch() {
  touch.read();
  bool touched = touch.isTouched && touch.touches > 0;
  bool onHeader = touched && touch.points[0].y < HEADER_H && modal == NO_MODAL;
  if (touched && !wasTouched) {
    touchStart = millis();
    if (onHeader) headerHoldStart = millis();
    else onTap(touch.points[0].x, touch.points[0].y);
  }
  // A long hold off the header flips the screen once per touch.
  if (touched && touchStart && !headerHoldStart && millis() - touchStart > FLIP_HOLD_MS) {
    toggleFlip();
    touchStart = 0;
  }
  if (headerHoldStart && !onHeader) {
    // Lifted before the reset hold time: a tap. Sliding off the header cancels.
    if (!touched) nextBrightness();
    headerHoldStart = 0;
  }
  if (headerHoldStart && millis() - headerHoldStart > RESET_HOLD_MS) resetWifi();
  wasTouched = touched;
}

// ---------- Main ----------

void setup() {
  Serial.begin(115200);
  gfx->begin();
  prefs.begin("statusboard");
  brightnessIndex = min((int)prefs.getUChar("bright", 0), BRIGHTNESS_COUNT - 1);
  ledcAttach(GFX_BL, 5000, 8);  // 5 kHz PWM, 8-bit duty
  applyBrightness();
  showMessage({"Connecting to Wi-Fi..."});

  touch.begin();
  flipped = prefs.getBool("flip", false);
  applyFlip();

  // Uses the saved login; if there is none or it fails, opens the setup hotspot and waits.
  WiFiManager wm;
  wm.setAPCallback([](WiFiManager *) {
    showMessage({"Wi-Fi setup", "1. On your phone, join Wi-Fi:", "    " SETUP_AP, "2. A setup page opens.",
                 "    (If not, browse to 192.168.4.1)", "3. Pick your network, enter password."});
  });
  if (!wm.autoConnect(SETUP_AP)) ESP.restart();
  Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
  MDNS.begin("statusboard");  // http://statusboard.local

  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed; sessions will not be saved");
  loadSessions();
  Serial.printf("Loaded %d saved sessions\n", sessions.size());

  // Listen as soon as Wi-Fi is up, so few events are lost while the board restarts.
  server.on("/hook", HTTP_POST, handleHook);
  const char *headers[] = {"X-Session-Name"};
  server.collectHeaders(headers, 1);
  server.begin();

  // Board clock for ages and stale checks. It syncs in the background; until then ages show "?".
  configTime(0, 0, "pool.ntp.org");
}

void loop() {
  server.handleClient();
  checkTouch();
  if (needSave && millis() - lastSave > SAVE_EVERY_MS) saveSessions();
  if (modal != NO_MODAL) {
    // The list is not redrawn while a box is open, so the box does not flicker.
    bool gone = modal == CONFIRM_HIDE && !findSession(modalIds[0]);
    if (gone || millis() - modalOpenedAt > MODAL_TIMEOUT_MS) closeModal();
  } else if (dirty || millis() - lastDraw > 30000) {
    draw();  // 30 s refresh keeps ages current
  }
  delay(10);
}
