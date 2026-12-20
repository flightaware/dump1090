#include "dump1090.h"

#include <curses.h>
#include <regex.h>
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <time.h>
#include <locale.h>
#include <ncurses.h>

#define TURN 4.0
#define TRAIL 0.8
#define FADE 2.4
#define FPS 30

#define PI 3.14159265358979323846
#define TAU (2.0 * PI)

#define SCOPE_RANGE_NM 24.0

typedef enum {
    SCOPE_MINIMAL = 0,
    SCOPE_CALLSIGN = 1,
    SCOPE_DETAIL = 2,
    SCOPE_MODE_COUNT
} ScopeMode;

//
//========================= Scope mode =====================================

static double distance_units_conversion;
static char  *distance_units_suffix;
static regex_t callsign_filter_regex;
int SCREEN_WIDTH;
int SCREEN_HEIGHT;
double CX;
double CY;
double R;
char **screen;
static double start_time;
int contacts = 0;
ScopeMode scopeMode = SCOPE_CALLSIGN;
bool showRadarSweep = false;

static int convert_altitude(int ft)
{
    if (Modes.metric)
        return (ft / 3.2828);
    else
        return ft;
}

static double normalize(double a)
{
    a = fmod(a, TAU);
    if (a < 0) a += TAU;
    return a;
}

static double bearing(double x, double y)
{
    return normalize(atan2(x - CX, CY - y));
}

static double ago(double sweep, double b)
{
    return normalize(sweep - b) / TAU * TURN;
}

static double distance(double x, double y)
{
    return hypot(x - CX, y - CY);
}

static double mt_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void put(int x, int y, char c)
{
    if (x >= 0 && x < SCREEN_WIDTH && y >= 0 && y < SCREEN_HEIGHT)
        screen[y][x] = c;
}

static void initialize_screen(void)
{
    getmaxyx(stdscr, SCREEN_HEIGHT, SCREEN_WIDTH);
    screen = realloc(screen, SCREEN_HEIGHT * sizeof(char *));
    CX = (SCREEN_WIDTH) / 2;
    CY = (SCREEN_HEIGHT-1) / 1;
    R = fmin(SCREEN_WIDTH * 0.45, SCREEN_HEIGHT * 0.9);

    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        screen[y] = realloc(screen[y], SCREEN_WIDTH + 1);
    }

    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        memset(screen[y], ' ', SCREEN_WIDTH);
        screen[y][SCREEN_WIDTH] = '\0';
    }

    // Outer ring.
    double rb = R + 1.5;
    for (double a = 0; a < TAU; a += 0.003) {
        int x = (int)round(CX + rb * sin(a));
        int y = (int)round((CY - rb * cos(a)) / 2.0);
        put(x, y, '.');
    }

    // Range rings.
    for (int ring = 1; ring <= 2; ring++) {
        double rr = R * ring / 3.0;

        for (double a = 0; a < TAU; a += 0.01) {
            int x = (int)round(CX + rr * sin(a));
            int y = (int)round((CY - rr * cos(a)) / 2.0);
            put(x, y, '.');
        }
    }

    memcpy(&screen[0][(SCREEN_WIDTH / 2) - 1], "000", 3);
    memcpy(&screen[SCREEN_HEIGHT - 1][(SCREEN_WIDTH / 2) - 1], "180", 3);
    memcpy(&screen[SCREEN_HEIGHT / 2][0], "270", 3);
    memcpy(&screen[SCREEN_HEIGHT / 2][SCREEN_WIDTH - 3], "090", 3);
}

static void plot_aircraft(struct aircraft *a)
{
    if (!trackDataValid(&a->position_valid))
        return;

    // Calculate distance from receiver in nautical miles.
    double range_nm = greatcircle(
        Modes.fUserLat,
        Modes.fUserLon,
        a->lat,
        a->lon
    ) / 1852.0;

    // Ignore aircraft outside radar range.
    if (range_nm > SCOPE_RANGE_NM)
        return;

    // Calculate bearing in radians.
    double brg = get_bearing(
        Modes.fUserLat,
        Modes.fUserLon,
        a->lat,
        a->lon
    ) * PI / 180.0;

    // Convert nautical miles into radar coordinates.
    double radial = (range_nm / SCOPE_RANGE_NM) * R;

    // Calculate Cartesian coordinates.
    double x = CX + radial * sin(brg);
    double y = CY - radial * cos(brg);

    // Convert radar coordinates into terminal coordinates.
    int screen_x = (int)round(x);
    int screen_y = (int)round(y / 2.0);

    // Draw aircraft marker.
    float headingDeg = fmod(a->track, 360.0);
    if (headingDeg < 0) headingDeg += 360.0;
    int direction = (int)round(headingDeg / 45.0) % 8;
    static const char *arrows[] = {
        "↑", "↗", "→", "↘",
        "↓", "↙", "←", "↖"
    };
    mvaddstr(screen_y, screen_x, arrows[direction]);

    int label_x = screen_x + 2;

    if (scopeMode == SCOPE_CALLSIGN || scopeMode == SCOPE_DETAIL) {
        char callsign[9];
        if (a->callsign[0] == '\0') {
            snprintf(callsign, sizeof(callsign), "%06X", a->addr);
        } else {
            snprintf(callsign, sizeof(callsign), "%.8s", a->callsign);
        }    
        mvaddnstr(screen_y, label_x, callsign, 8);
    }

    if (scopeMode == SCOPE_DETAIL) {
        char heading[20];
        snprintf(heading, sizeof(heading), "%03.0f°", a->track);
        mvaddstr(
            screen_y + 1,
            label_x,
            heading
        );

        if (trackDataValid(&a->altitude_geom_valid) && convert_altitude(a->altitude_geom) > 0) {
            char altitude[20];

            if (convert_altitude(a->altitude_geom) >= 1000 || convert_altitude(a->altitude_geom) <= -1000) {
                snprintf(altitude, sizeof(altitude), "%.1fk", convert_altitude(a->altitude_geom) / 1000.0);
            } else {
                snprintf(altitude, sizeof(altitude), "%5d", convert_altitude(a->altitude_geom));
            }

            switch (Modes.interactive_distance_units) {
                case UNIT_FEET:
                    snprintf(altitude + strlen(altitude), sizeof(altitude) - strlen(altitude), " %s", "ft");
                break;
                case UNIT_METERS:
                    snprintf(altitude + strlen(altitude), sizeof(altitude) - strlen(altitude), " %s", "m");
                break;
                default:
                break;
            }

            mvaddstr(screen_y + 2, label_x, altitude);
        }
    }
}

static void render(double t)
{
    double sweep = normalize((t / TURN) * TAU);
    struct aircraft *a = Modes.aircrafts;
    uint64_t now = mstime();

    initialize_screen();

    if (showRadarSweep) {
        for (int y = 0; y < SCREEN_HEIGHT; y++) {
            for (int x = 0; x < SCREEN_WIDTH; x++) {

                double px = x;
                double py = y * 2.0 + 0.5;

                if (distance(px, py) >= R - 0.3) continue;

                double b = bearing(px, py);
                double elapsed = ago(sweep, b);
                double a = elapsed / TURN * TAU;

                if (a < TRAIL) {
                    if (a < 0.08)
                        screen[y][x] = '#';
                    else if (a < 0.3)
                        screen[y][x] = '+';
                    else
                        screen[y][x] = '.';
                }
            }
        }
    }
    
    char info[64];
    if (scopeMode == SCOPE_MINIMAL) {
        snprintf(info, sizeof(info), "MODE: MINIMAL");
        memcpy(&screen[0][0], info, strlen(info));  
    } else if (scopeMode == SCOPE_CALLSIGN) {
        snprintf(info, sizeof(info), "MODE: CALL SIGN");
        memcpy(&screen[0][0], info, strlen(info));
    } else if (scopeMode == SCOPE_DETAIL) {
        snprintf(info, sizeof(info), "MODE: DETAIL");
        memcpy(&screen[0][0], info, strlen(info));
    }
    memcpy(&screen[0][0], info, strlen(info));
    snprintf(info, sizeof(info), "RNG 24 NM");
    memcpy(&screen[0][SCREEN_WIDTH - strlen(info)], info, strlen(info));
    snprintf(info, sizeof(info), "CONTACTS %d", contacts);
    memcpy(&screen[SCREEN_HEIGHT - 1][0], info, strlen(info));
    snprintf(info, sizeof(info), "RINGS 8 NM");
    memcpy(&screen[SCREEN_HEIGHT - 1][SCREEN_WIDTH - strlen(info)], info, strlen(info));

    put((int)CX, (int)(CY / 2.0), '.');
    
    printf("\033[H");

    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        mvaddnstr(y, 0, screen[y], SCREEN_WIDTH);
    }

    contacts = 0;
    while (a) {
        if (a->reliable &&
            (now - a->seen) < Modes.interactive_display_ttl &&
            (Modes.interactive_callsign_filter == NULL ||
            a->callsign_matched ||
            regexec(&callsign_filter_regex, a->callsign, 0, NULL, 0) == 0))
        {
            a->callsign_matched = 1;
            contacts++;
            plot_aircraft(a);
        }

        a = a->next;
    }

    refresh();
}

void scopeInit() {
    if (!Modes.scope) {
        return;
    }

    switch(Modes.interactive_distance_units) {
        case UNIT_NAUTICAL_MILES:
            distance_units_conversion = 0.53996;
            distance_units_suffix = "nm";
            break;
        case UNIT_STATUTE_MILES:
            distance_units_conversion = 0.621371;
            distance_units_suffix = "sm";
            break;
        case UNIT_KILOMETERS:
            distance_units_conversion = 1.0;
            distance_units_suffix = "km";
            break;
    }

    if (Modes.interactive_callsign_filter) {
        int rc = regcomp(&callsign_filter_regex, Modes.interactive_callsign_filter, REG_EXTENDED | REG_NOSUB | REG_ICASE);
        if (rc != 0) {
            char msg[256];
            regerror(rc, &callsign_filter_regex, msg, sizeof(msg));
            fprintf(stderr, "Unable to parse filter '%s': %s\n", Modes.interactive_callsign_filter, msg);
            exit(1);
        }
    }

    setlocale(LC_ALL, "");
    initscr();
    cbreak();
    noecho();
    nodelay(stdscr, TRUE); 
    clear();
    refresh();
    start_time = mt_time();
}

void scopeCleanup(void) {
    if (Modes.scope) {
        regfree(&callsign_filter_regex);
        endwin();
    }
}

void scopeNoConnection(void) {
    if (!Modes.scope) return;
    mvprintw(0, 0, "  /!\\ input connection lost /!\\ ");
    refresh();
}

void scopeShowData(void) {
    if (!Modes.scope) return;
    clear();
    int ch = getch();
    if (ch == ' ') scopeMode = (scopeMode + 1) % SCOPE_MODE_COUNT;
    if (ch == 's' || ch == 'S') showRadarSweep = !showRadarSweep;
    double t = mt_time() - start_time;
    render(t);
    refresh();
}
