#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>
#include <string.h>
#include <signal.h>
#include <math.h>
#include <sys/types.h>
#include <sys/wait.h>

#define W 60
#define H 20

#define MAX_BULLETS 120
#define ENEMY_COUNT 10

// Enemy is anchored at x,y and occupies x and x+1 as "<3"
typedef struct { int x, y; bool alive; } Enemy;

typedef struct {
    int x, y;
    bool active;
    long long missPenaltyUnits; // QUARTER-point units (0.25 each)
} Bullet;

static struct termios old_tio;
static volatile sig_atomic_t g_should_quit = 0;

/* ---------------- Sounds ---------------- */

typedef enum { SND_SHOOT, SND_HIT, SND_MISS, SND_ROUND } SoundEvent;

static void spawn_cmd_detached(const char *cmd) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
        _exit(0);
    }
    if (pid > 0) {
        int status;
        (void)waitpid(pid, &status, WNOHANG);
    }
}

static void bell_once(void) {
    putchar('\a');
    fflush(stdout);
}

static void play_sound(SoundEvent e) {
#if defined(__APPLE__)
    switch (e) {
        case SND_SHOOT: spawn_cmd_detached("osascript -e 'beep 1' >/dev/null 2>&1"); break;
        case SND_HIT:   spawn_cmd_detached("osascript -e 'beep 2' >/dev/null 2>&1"); break;
        case SND_MISS:  spawn_cmd_detached("osascript -e 'beep 1' >/dev/null 2>&1"); break;
        case SND_ROUND: spawn_cmd_detached("osascript -e 'beep 3' >/dev/null 2>&1"); break;
    }
#else
    switch (e) {
        case SND_SHOOT:
            spawn_cmd_detached("command -v paplay >/dev/null 2>&1 && paplay /usr/share/sounds/freedesktop/stereo/message.oga >/dev/null 2>&1 || true");
            bell_once();
            break;
        case SND_HIT:
            spawn_cmd_detached("command -v paplay >/dev/null 2>&1 && paplay /usr/share/sounds/freedesktop/stereo/complete.oga >/dev/null 2>&1 || true");
            bell_once();
            break;
        case SND_MISS:
            spawn_cmd_detached("command -v paplay >/dev/null 2>&1 && paplay /usr/share/sounds/freedesktop/stereo/dialog-warning.oga >/dev/null 2>&1 || true");
            bell_once();
            break;
        case SND_ROUND:
            spawn_cmd_detached("command -v paplay >/dev/null 2>&1 && paplay /usr/share/sounds/freedesktop/stereo/service-login.oga >/dev/null 2>&1 || true");
            bell_once();
            break;
    }
#endif
}

/* ---------------- Terminal handling ---------------- */

static void leave_alt_screen(void) {
    printf("\x1b[?1049l");
    fflush(stdout);
}

static void restore_terminal(void) {
    leave_alt_screen();
    tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
    printf("\x1b[?25h\x1b[0m");
    fflush(stdout);
}

static void enter_alt_screen(void) {
    printf("\x1b[?1049h\x1b[H");
    fflush(stdout);
}

static void set_raw_terminal(void) {
    struct termios t;
    tcgetattr(STDIN_FILENO, &old_tio);
    t = old_tio;

    t.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
    t.c_cc[VMIN]  = 0;
    t.c_cc[VTIME] = 0;

    tcsetattr(STDIN_FILENO, TCSANOW, &t);

    printf("\x1b[?25l"); // hide cursor
    fflush(stdout);

    atexit(restore_terminal);
}

static void on_sigint(int sig) {
    (void)sig;
    g_should_quit = 1;
}

/* ---------------- Input ---------------- */

static int kbhit(void) {
    fd_set set;
    struct timeval tv = {0, 0};
    FD_ZERO(&set);
    FD_SET(STDIN_FILENO, &set);
    return select(STDIN_FILENO + 1, &set, NULL, NULL, &tv) > 0;
}

static int read_key(void) {
    unsigned char c;
    if (read(STDIN_FILENO, &c, 1) != 1) return 0;
    return (int)c;
}

// Returns: -1 = left, +1 = right, 2 = shoot, 9 = quit, 0 = none
static int handle_input(void) {
    if (!kbhit()) return 0;

    int c = read_key();
    if (c == 0) return 0;

    if (c == 'k' || c == 'K') return 9;
    if (c == ' ') return 2;

    if (c == 'a' || c == 'A') return -1;
    if (c == 'd' || c == 'D') return +1;

    // Arrow keys: ESC [ C/D
    if (c == 27) {
        int c2 = read_key();
        int c3 = read_key();
        if (c2 == '[') {
            if (c3 == 'D') return -1;
            if (c3 == 'C') return +1;
        }
    }
    return 0;
}

/* ---------------- Rendering helpers ---------------- */

static void home_cursor(void) {
    printf("\x1b[H");
}

static void draw_border(char buf[H][W + 1]) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) buf[y][x] = ' ';
        buf[y][W] = '\0';
    }

    for (int x = 0; x < W; x++) { buf[0][x] = '-'; buf[H - 1][x] = '-'; }
    for (int y = 0; y < H; y++) { buf[y][0] = '|'; buf[y][W - 1] = '|'; }

    buf[0][0] = buf[0][W - 1] = '+';
    buf[H - 1][0] = buf[H - 1][W - 1] = '+';
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void put_text_center(char buf[H][W + 1], int y, const char *msg) {
    int len = (int)strlen(msg);
    int start = (W - len) / 2;
    start = clamp_int(start, 1, W - 2);
    if (y <= 0 || y >= H - 1) return;
    for (int i = 0; i < len && (start + i) < W - 1; i++) {
        buf[y][start + i] = msg[i];
    }
}

/* ---------------- Game helpers ---------------- */

static void spawn_enemies(Enemy enemies[ENEMY_COUNT]) {
    // Keep them spaced so "<3" doesn't overlap: gap >= 3
    int startX = 4;
    int gap = 5;
    int y = 2;

    for (int i = 0; i < ENEMY_COUNT; i++) {
        enemies[i].x = startX + i * gap;
        // Clamp so x+1 fits inside
        if (enemies[i].x > W - 3) enemies[i].x = W - 3;
        enemies[i].y = y;
        enemies[i].alive = true;
    }
}

static int count_alive(Enemy enemies[ENEMY_COUNT]) {
    int alive = 0;
    for (int i = 0; i < ENEMY_COUNT; i++) if (enemies[i].alive) alive++;
    return alive;
}

/* ---- QUARTER UNIT FORMATTER (supports negatives) ---- */
static void format_quarters(long long units, char out[32]) {
    long long a = llabs(units);
    int q = (int)(a % 4);
    long long w = a / 4;
    const char *suf[] = {".0", ".25", ".5", ".75"};
    snprintf(out, 32, "%s%lld%s", units < 0 ? "-" : "", w, suf[q]);
}

int main(void) {
    signal(SIGINT, on_sigint);

    set_raw_terminal();
    enter_alt_screen();

    Enemy enemies[ENEMY_COUNT];
    Bullet bullets[MAX_BULLETS];
    memset(bullets, 0, sizeof(bullets));
    spawn_enemies(enemies);

    int gunX = W / 2;
    int gunY = H - 2;

    int enemyDir = +1;

    int round = 1;
    unsigned long pointsPerHit = 1; // 1,2,4,8...
    long long scoreUnits = 0;        // quarter units (can be negative)

    double speedMult = 1.0;
    const double baseDelay = 8.0;

    int roundBannerFrames = 60;
    char roundBannerText[64];
    snprintf(roundBannerText, sizeof(roundBannerText), "ROUND %d STARTS!", round);

    int enemyMoveTick = 0;

    while (!g_should_quit) {
        int enemyMoveEvery = (int)ceil(baseDelay / speedMult);
        if (enemyMoveEvery < 1) enemyMoveEvery = 1;

        int action = handle_input();
        if (action == 9) break;

        if (action == -1 && gunX > 1) gunX--;
        if (action == +1 && gunX < W - 2) gunX++;

        if (action == 2) {
            // Miss penalty: R1=0.25, R2=0.5, R3=1.0... (quarter-units: 1,2,4,...)
            long long missPenaltyUnits = (long long)pointsPerHit;

            for (int i = 0; i < MAX_BULLETS; i++) {
                if (!bullets[i].active) {
                    bullets[i].active = true;
                    bullets[i].x = gunX;
                    bullets[i].y = gunY - 1;
                    bullets[i].missPenaltyUnits = missPenaltyUnits;
                    play_sound(SND_SHOOT);
                    break;
                }
            }
        }

        // bullets
        for (int i = 0; i < MAX_BULLETS; i++) {
            if (!bullets[i].active) continue;

            bullets[i].y -= 1;

            if (bullets[i].y <= 1) {
                bullets[i].active = false;
                scoreUnits -= bullets[i].missPenaltyUnits;
                play_sound(SND_MISS);
            }
        }

        // enemies
        enemyMoveTick++;
        if (enemyMoveTick >= enemyMoveEvery) {
            enemyMoveTick = 0;

            bool needDrop = false;
            for (int i = 0; i < ENEMY_COUNT; i++) {
                if (!enemies[i].alive) continue;
                int nx = enemies[i].x + enemyDir;

                // Because enemy is "<3" occupying nx and nx+1,
                // valid x range is [1 .. W-3]
                if (nx <= 1 || nx >= W - 3) { needDrop = true; break; }
            }

            if (needDrop) {
                enemyDir *= -1;
                for (int i = 0; i < ENEMY_COUNT; i++) {
                    if (!enemies[i].alive) continue;
                    enemies[i].y += 1;

                    // infinite mode wrap like before
                    if (enemies[i].y >= gunY) enemies[i].y = 2;
                }
            } else {
                for (int i = 0; i < ENEMY_COUNT; i++) {
                    if (!enemies[i].alive) continue;
                    enemies[i].x += enemyDir;
                }
            }
        }

        // collisions (hit if bullet hits either char of "<3")
        for (int b = 0; b < MAX_BULLETS; b++) {
            if (!bullets[b].active) continue;

            for (int i = 0; i < ENEMY_COUNT; i++) {
                if (!enemies[i].alive) continue;

                if (bullets[b].y == enemies[i].y &&
                    (bullets[b].x == enemies[i].x || bullets[b].x == enemies[i].x + 1)) {
                    bullets[b].active = false;
                    enemies[i].alive = false;
                    scoreUnits += (long long)(4 * pointsPerHit); // +pointsPerHit points
                    play_sound(SND_HIT);
                    break;
                }
            }
        }

        // next round
        if (count_alive(enemies) == 0) {
            round++;
            speedMult *= 1.5;
            pointsPerHit *= 2;

            spawn_enemies(enemies);

            roundBannerFrames = 60;
            snprintf(roundBannerText, sizeof(roundBannerText), "ROUND %d STARTS!", round);
            play_sound(SND_ROUND);
        }

        // render
        char buf[H][W + 1];
        draw_border(buf);

        char scoreStr[32], missStr[32], hitStr[32];
        format_quarters(scoreUnits, scoreStr);
        format_quarters((long long)pointsPerHit, missStr);
        format_quarters((long long)(4 * pointsPerHit), hitStr);

        /* ---------------- HUD (FIXED) ---------------- */
        char hudLeft[220];
        snprintf(hudLeft, sizeof(hudLeft),
                 " Round:%d  Score:%s  +Hit:%s  -Miss:%s  Speed:%.2fx ",
                 round, scoreStr, hitStr, missStr, speedMult);

        const char *quitStr = "Quit:K";
        int qlen = (int)strlen(quitStr);

        // quit starts flush-right inside border (last inside col is W-2)
        int qStart = (W - 1) - qlen;
        if (qStart < 1) qStart = 1;

        // Stop HUD BEFORE Quit area, leaving 1 space gap
        int hudMaxInside = qStart - 2;
        if (hudMaxInside < 1) hudMaxInside = 1;

        for (int i = 0; hudLeft[i]; i++) {
            int col = 1 + i;               // inside columns: 1..W-2
            if (col > hudMaxInside) break;
            buf[1][col] = hudLeft[i];
        }

        // gap before quit if possible
        if (qStart - 1 >= 1) buf[1][qStart - 1] = ' ';

        // draw quit
        for (int i = 0; i < qlen && (qStart + i) < W - 1; i++) {
            buf[1][qStart + i] = quitStr[i];
        }
        /* -------------------------------------------- */

        // enemies as "<3" (FIXED bounds so never spill outside border)
        for (int i = 0; i < ENEMY_COUNT; i++) {
            if (!enemies[i].alive) continue;
            int x = enemies[i].x, y = enemies[i].y;

            // Need x and x+1 inside the play area => x <= W-3
            if (y > 0 && y < H - 1 && x >= 1 && x <= W - 3) {
                buf[y][x] = '<';
                buf[y][x + 1] = '3';
            }
        }

        // bullets
        for (int i = 0; i < MAX_BULLETS; i++) {
            if (!bullets[i].active) continue;
            int x = bullets[i].x, y = bullets[i].y;
            if (x > 0 && x < W - 1 && y > 0 && y < H - 1) buf[y][x] = '|';
        }

        // gun
        buf[gunY][gunX] = '^';
        if (gunX - 1 > 1) buf[gunY][gunX - 1] = '_';
        if (gunX + 1 < W - 2) buf[gunY][gunX + 1] = '_';

        // round banner
        if (roundBannerFrames > 0) {
            put_text_center(buf, H / 2, roundBannerText);
            put_text_center(buf, H / 2 + 1, "CLEAR THE ROW!");
            roundBannerFrames--;
        }

        home_cursor();
        for (int y = 0; y < H; y++) printf("%s\n", buf[y]);
        fflush(stdout);

        usleep(30000);
    }

    return 0;
}
