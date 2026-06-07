/*
 * ASCII Flappy Bird — ESP32 Cheap Yellow Display (CYD)
 * Board  : ESP32-2432S028R
 * Display: ILI9341 320×240, TFT_eSPI
 * Touch  : XPT2046 on VSPI
 *
 * All game objects are rendered as ASCII characters, following the style of
 * ASCII-Aquarium.  The score overlay reuses the kAsciiClockSmallGlyphs digit
 * tables from that project verbatim.
 *
 * Tap anywhere on screen to flap.  Survive the pipes!
 */

#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <cstring>
#include <cstdio>

// ── Touch (VSPI) ──────────────────────────────────────────────────────────────
#define XPT2046_IRQ  36
#define XPT2046_MOSI 32
#define XPT2046_MISO 39
#define XPT2046_CLK  25
#define XPT2046_CS   33
#define PIN_BL       21

// ── Screen ────────────────────────────────────────────────────────────────────
#define SW 320
#define SH 240

// ── Font 2 character cell (TFT_eSPI built-in, setTextSize(1)) ─────────────────
// Each glyph is ~12 px wide × 16 px tall.  Measured empirically; the Aquarium
// uses the same constant (strlen(glyph) * 12) for width estimates.
#define CW 12
#define CH 16

// ── Ground strip (2 rows of '~' at the bottom) ────────────────────────────────
#define GROUND_Y (SH - CH * 2 - 2)   // 206 px — top of ground

// ── Bird — 3 chars wide × 2 rows tall ────────────────────────────────────────
// Row 0:  "(o>"   — round head, eye, beak pointing right
// Row 1:  "/^\\"  — wings spread up (flapping)
//         "/v\\"  — wings down (falling / idle)
#define BIRD_W  (3 * CW)   // 36 px
#define BIRD_H  (2 * CH)   // 32 px
#define BIRD_CX 72
#define HIT_PAD 5

#define GRAVITY  0.40f
#define FLAP_VEL -7.5f

// ── Pipes — 4 chars wide ─────────────────────────────────────────────────────
// Body:  "|  |"    Cap: "[==]"
#define NUM_PIPES    2
#define PIPE_W       (4 * CW)   // 48 px
#define PIPE_GAP     80
#define PIPE_SPEED   3
#define PIPE_SPACING 224
#define GAP_MIN      60
#define GAP_MAX      (GROUND_Y - 60)   // 146

// ── RGB-565 colour helper ─────────────────────────────────────────────────────
static inline constexpr uint16_t RGB565(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
}

// Terminal-green-on-black palette — matches the ASCII-Aquarium dark aesthetic
static const uint16_t C_SKY_TOP  = RGB565(0,   4,  18);
static const uint16_t C_SKY_BOT  = RGB565(0,   8,  32);
static const uint16_t C_GND_BG   = RGB565(8,  22,   4);
static const uint16_t C_PIPE_CAP = RGB565(0,  220,  50);   // bright terminal green
static const uint16_t C_PIPE_BOD = RGB565(0,  110,  24);   // darker green body
static const uint16_t C_GND_ROW1 = RGB565(0,  200,  50);   // bright ground tilde
static const uint16_t C_GND_ROW2 = RGB565(0,  110,  24);   // dim second row
static const uint16_t C_STAR     = RGB565(38,  70, 110);   // dim star
static const uint16_t C_BIRD_B   = RGB565(255, 215,   0);  // golden body + beak
static const uint16_t C_BIRD_W   = RGB565(255, 140,   0);  // amber wing
static const uint16_t C_SCORE    = RGB565(80,  220, 255);  // cyan score
static const uint16_t C_BORDER   = RGB565(0,   200,  50);  // green overlay border
static const uint16_t C_RED      = RGB565(255,  60,  60);
static const uint16_t C_YELLOW   = RGB565(255, 220,   0);
static const uint16_t C_WHITE    = 0xFFFF;
static const uint16_t C_BLACK    = 0x0000;

// ── ASCII art digit glyphs ────────────────────────────────────────────────────
// Taken verbatim from ASCII-Aquarium's kAsciiClockSmallGlyphs table (4 rows).
static const char* kDigit[10][4] = {
    {"  __",  " /  \\", "| () |", " \\__/"},  // 0
    {" _",    "/ |",    "| |",    "|_|"  },   // 1
    {" ___",  "|_  )",  " / /",   "/___|"},   // 2
    {" ____", "|__ /",  " |_ \\", "|___/"},   // 3
    {" _ _",  "| | |",  "|_  _|", "  |_|"},   // 4
    {" ___",  "| __|",  "|__ \\", "|___/"},   // 5
    {"  __",  " / /",   "/ _ \\", "\\___/"},  // 6
    {" ____", "|__  |", "  / /",  " /_/" },   // 7
    {" ___",  "( _ )",  "/ _ \\", "\\___/"},  // 8
    {" ___",  "/ _ \\", "\\_, /", " /_/" },   // 9
};
// Fixed column pitch per digit (chars).  Max glyph is 6 chars wide; add 1 gap.
static const int kDigitColW = 7;

// ── State machine ─────────────────────────────────────────────────────────────
enum GameState : uint8_t { S_MENU, S_PLAY, S_DEAD };
struct Pipe { float x; int gapY; bool passed; };

// ── Globals ──────────────────────────────────────────────────────────────────
TFT_eSPI    tft;
TFT_eSprite spr(&tft);

SPIClass            touchSPI(VSPI);
XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);

GameState gState;
float     birdY, birdVel;
Pipe      pipes[NUM_PIPES];
int       score, best;
bool      prevTouched;
uint32_t  lastFrame;

// ── Low-level ASCII helpers (mirrors the Aquarium's drawChar / drawString) ────
static void aStr(int x, int y, const char* s, uint16_t col) {
    spr.setTextFont(2);
    spr.setTextSize(1);
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(col);
    spr.drawString(s, x, y);
}

static void aChr(int x, int y, char c, uint16_t col) {
    spr.setTextFont(2);
    spr.setTextSize(1);
    spr.setTextColor(col);
    spr.drawChar((uint16_t)c, x, y);
}

// ── Background ────────────────────────────────────────────────────────────────
// Static star positions (hand-placed, like the Aquarium's decorative objects)
static const int16_t kStarX[] = {18, 54, 96, 140, 182, 228, 274, 310,
                                   36, 78, 158, 200, 248, 290, 12, 118};
static const int16_t kStarY[] = {14, 30,  10,  24,  12,   8,  26,  16,
                                   48,  8,  40,  20,  34,  28, 52,  44};

static void drawBackground() {
    // Two-tone dark sky
    spr.fillRect(0, 0,           SW, GROUND_Y / 2,         C_SKY_TOP);
    spr.fillRect(0, GROUND_Y/2,  SW, GROUND_Y-GROUND_Y/2,  C_SKY_BOT);

    // Star field — single-character dots, exactly like the Aquarium's bubbles
    for (int i = 0; i < 16; i++) {
        aChr(kStarX[i], kStarY[i], (i == 10 ? '+' : '.'), C_STAR);
    }

    // Ground — two rows of '~' on a dark fill
    spr.fillRect(0, GROUND_Y, SW, SH - GROUND_Y, C_GND_BG);
    int cols = SW / CW + 2;
    for (int c = 0; c < cols; c++) {
        aChr(c * CW, GROUND_Y,      '~', C_GND_ROW1);
        aChr(c * CW, GROUND_Y + CH, '~', C_GND_ROW2);
    }
}

// ── Pipe ──────────────────────────────────────────────────────────────────────
static void drawPipe(const Pipe& p) {
    int px   = (int)p.x;
    if (px + PIPE_W < 0 || px >= SW) return;

    int topH = p.gapY - PIPE_GAP / 2;   // height of top pipe in px
    int botY = p.gapY + PIPE_GAP / 2;   // y where bottom pipe starts

    // Top pipe — body rows then cap
    if (topH >= CH) {
        int capY = topH - CH;
        for (int y = 0; y < capY; y += CH) aStr(px, y, "|  |", C_PIPE_BOD);
        aStr(px, capY, "[==]", C_PIPE_CAP);
    } else if (topH > 0) {
        aStr(px, 0, "[==]", C_PIPE_CAP);
    }

    // Bottom pipe — cap then body rows
    if (botY < GROUND_Y) {
        aStr(px, botY, "[==]", C_PIPE_CAP);
        for (int y = botY + CH; y < GROUND_Y; y += CH)
            aStr(px, y, "|  |", C_PIPE_BOD);
    }
}

// ── Bird ──────────────────────────────────────────────────────────────────────
// Two-row ASCII art — the same single-line-per-entity approach as the Aquarium.
//   Row 0:  "(o>"  — round head (paren), eye (o), beak (>)
//   Row 1:  "/^\\" — wings flung up when flapping or rising
//           "/v\\" — wings drooped when falling
static void drawBird(int cx, int cy) {
    int tiltY = (int)(birdVel * 0.55f);
    if (tiltY < -8) tiltY = -8;
    if (tiltY >  8) tiltY =  8;

    int bx = cx - BIRD_W / 2;
    int by = cy - BIRD_H / 2 + tiltY;

    bool wingUp = (birdVel < -1.0f) || ((millis() / 160) & 1);

    aStr(bx, by,      "(o>",                      C_BIRD_B);
    aStr(bx, by + CH, wingUp ? "/^\\" : "/v\\",   C_BIRD_W);
}

// ── ASCII art score (borrowed digit tables) ───────────────────────────────────
// Renders sc using the Aquarium's 4-row small-clock digit glyphs, centred on cx.
static void drawAsciiScore(int sc, int cx, int y) {
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", sc);
    int len    = (int)strlen(buf);
    int startX = cx - len * kDigitColW * CW / 2;

    for (int d = 0; d < len; d++) {
        int dig = buf[d] - '0';
        int dx  = startX + d * kDigitColW * CW;
        for (int row = 0; row < 4; row++) {
            aStr(dx, y + row * CH, kDigit[dig][row], C_SCORE);
        }
    }
}

// ── Live HUD (during play) ────────────────────────────────────────────────────
static void drawHUD() {
    spr.setTextFont(2);
    spr.setTextSize(2);
    spr.setTextDatum(TC_DATUM);
    spr.setTextColor(C_SCORE);
    spr.drawNumber(score, SW / 2, 4);
}

// ── Game-over overlay ─────────────────────────────────────────────────────────
static void drawOverlay() {
    // Box
    int bx = 42, by = 44, bw = 236, bh = 154;
    spr.fillRect(bx, by, bw, bh, C_BLACK);
    spr.drawRect(bx,   by,   bw,   bh,   C_BORDER);
    spr.drawRect(bx+1, by+1, bw-2, bh-2, C_BORDER);

    // "GAME OVER" — Font 2 × size 2, centred
    spr.setTextFont(2);
    spr.setTextSize(2);
    spr.setTextDatum(TC_DATUM);
    spr.setTextColor(C_RED);
    spr.drawString("GAME OVER", SW / 2, by + 8);

    // Aquarium-style ASCII art score digits
    drawAsciiScore(score, SW / 2, by + 38);

    // Best / tap-prompt in small Font 2
    spr.setTextSize(1);
    spr.setTextDatum(TC_DATUM);

    if (best > 0) {
        char buf[20];
        snprintf(buf, sizeof(buf), "Best: %d", best);
        spr.setTextColor(C_WHITE);
        spr.drawString(buf, SW / 2, by + 108);
    }

    spr.setTextColor(C_YELLOW);
    spr.drawString("[ Tap to restart ]", SW / 2, by + 126);
}

// ── Full frame ────────────────────────────────────────────────────────────────
static void renderFrame(bool overlay) {
    drawBackground();
    for (int i = 0; i < NUM_PIPES; i++) drawPipe(pipes[i]);
    drawBird(BIRD_CX, (int)birdY);
    drawHUD();
    if (overlay) drawOverlay();
    spr.pushSprite(0, 0);
}

// ── Menu screen ───────────────────────────────────────────────────────────────
static void renderMenu() {
    drawBackground();

    // Decorative pipe columns flanking the title (left and right)
    for (int y = 0; y < 110; y += CH) {
        aStr(0,   y, "|  |", C_PIPE_BOD);
        aStr(272, y, "|  |", C_PIPE_BOD);
    }
    aStr(0,   112, "[==]", C_PIPE_CAP);
    aStr(272, 112, "[==]", C_PIPE_CAP);

    // Title: Font 2 × size 3 for "FLAPPY", size 2 for "BIRD"
    // At size 3: each char ≈ 36 px wide.  "FLAPPY" (6 ch) = 216 px → fits centred.
    spr.setTextFont(2);
    spr.setTextDatum(TC_DATUM);
    spr.setTextSize(3);
    spr.setTextColor(C_PIPE_CAP);
    spr.drawString("FLAPPY", SW / 2, 14);
    spr.setTextSize(2);
    spr.setTextColor(C_WHITE);
    spr.drawString("B  I  R  D", SW / 2, 66);

    // Animated demo bird (size 2 so it matches the title scale)
    bool wingUp = (millis() / 200) & 1;
    spr.setTextSize(2);
    spr.setTextDatum(TC_DATUM);
    spr.setTextColor(C_BIRD_B);
    spr.drawString("(o>", SW / 2, 122);
    spr.setTextColor(C_BIRD_W);
    spr.drawString(wingUp ? "/^\\" : "/v\\", SW / 2, 154);

    // Tap-to-start prompt (size 1, verified ≤ 26 chars)
    aStr(66, 188, "~~~  [ Tap to Start ]  ~~~", C_YELLOW);

    if (best > 0) {
        char buf[20];
        snprintf(buf, sizeof(buf), "Best: %d", best);
        spr.setTextFont(2);
        spr.setTextSize(1);
        spr.setTextDatum(TC_DATUM);
        spr.setTextColor(C_SCORE);
        spr.drawString(buf, SW / 2, 214);
    }

    spr.pushSprite(0, 0);
}

// ── Game helpers ──────────────────────────────────────────────────────────────
static void resetGame() {
    birdY   = SH / 2.0f;
    birdVel = 0.0f;
    score   = 0;
    for (int i = 0; i < NUM_PIPES; i++) {
        pipes[i].x      = SW + i * PIPE_SPACING;
        pipes[i].gapY   = random(GAP_MIN, GAP_MAX);
        pipes[i].passed = false;
    }
    gState = S_PLAY;
}

static bool tapped() {
    bool now  = ts.tirqTouched() && ts.touched();
    bool edge = now && !prevTouched;
    prevTouched = now;
    return edge;
}

static bool colliding() {
    int bx = BIRD_CX - BIRD_W / 2 + HIT_PAD;
    int by = (int)birdY - BIRD_H / 2 + HIT_PAD;
    int bw = BIRD_W  - HIT_PAD * 2;
    int bh = BIRD_H  - HIT_PAD * 2;

    if (by <= 0 || by + bh >= GROUND_Y) return true;

    for (int i = 0; i < NUM_PIPES; i++) {
        int px = (int)pipes[i].x;
        if (bx + bw > px && bx < px + PIPE_W) {
            if (by < pipes[i].gapY - PIPE_GAP / 2 ||
                by + bh > pipes[i].gapY + PIPE_GAP / 2)
                return true;
        }
    }
    return false;
}

// ── setup / loop ──────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);

    pinMode(PIN_BL, OUTPUT);
    digitalWrite(PIN_BL, HIGH);

    tft.init();
    tft.setRotation(1);
    tft.fillScreen(TFT_BLACK);

    // 8-bit colour: 320×240×1 = 76 800 B — fits in ESP32 internal SRAM.
    spr.setColorDepth(8);
    if (!spr.createSprite(SW, SH)) {
        Serial.println("ERROR: sprite alloc failed");
        while (true) { digitalWrite(PIN_BL, !digitalRead(PIN_BL)); delay(300); }
    }

    touchSPI.begin(XPT2046_CLK, XPT2046_MISO, XPT2046_MOSI, XPT2046_CS);
    ts.begin(touchSPI);
    ts.setRotation(1);

    randomSeed(analogRead(34));

    gState      = S_MENU;
    best        = 0;
    prevTouched = false;
    lastFrame   = millis();
}

void loop() {
    uint32_t now = millis();
    if (now - lastFrame < 16) return;   // ~60 fps cap
    lastFrame = now;

    bool tap = tapped();

    switch (gState) {

        case S_MENU:
            renderMenu();
            if (tap) resetGame();
            break;

        case S_PLAY:
            if (tap) birdVel = FLAP_VEL;

            birdVel += GRAVITY;
            birdY   += birdVel;

            for (int i = 0; i < NUM_PIPES; i++) {
                pipes[i].x -= PIPE_SPEED;

                // Recycle pipe that scrolled off the left edge
                if (pipes[i].x + PIPE_W < 0) {
                    float maxX = 0;
                    for (int j = 0; j < NUM_PIPES; j++)
                        if (pipes[j].x > maxX) maxX = pipes[j].x;
                    pipes[i].x      = maxX + PIPE_SPACING;
                    pipes[i].gapY   = random(GAP_MIN, GAP_MAX);
                    pipes[i].passed = false;
                }

                if (!pipes[i].passed && pipes[i].x + PIPE_W < BIRD_CX - BIRD_W / 2) {
                    pipes[i].passed = true;
                    score++;
                }
            }

            if (colliding()) {
                if (score > best) best = score;
                gState = S_DEAD;
            }

            renderFrame(false);
            break;

        case S_DEAD:
            renderFrame(true);
            if (tap) resetGame();
            break;
    }
}
