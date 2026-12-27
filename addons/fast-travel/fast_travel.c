// Fast travel between safe houses.
//
// A safe house is an indoor scene with a bed. It is recorded the first time
// you walk into it. While inside one:
//
//   [   pick the next visited safe house in this region and show the trip
//   ]   travel there (keys are set in fast-travel.cfg)
//
// A trip costs one item (see fast-travel.cfg) and passes game time for the
// walk you skipped, burning calories at walking pace. Nothing stops you from
// leaving without enough food or water.
//
// The trip replays the scene-transition data the game itself used when you
// first walked through that door, so the interior loads with its own saved
// contents.
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "tld_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// UnityEngine.KeyCode values. F8 is taken by a debug readout in the game.
static int cfg_key_next = 91; // [
static int cfg_key_go = 93;   // ]
static int cfg_key_pack_go = 93; // ]: starts the trip from the pack screen
static int cfg_picker_journal = 1; // 1: pick the destination in the journal; 0: on the map
static int cfg_curated_only = 1;   // 1: only places on the curated list are destinations
static int cfg_hubs = 1;           // 1: the player picks one hub per region; the curated list only names places
static float cfg_hub_cooldown_days = 10.0f; // game days before a region's hub can be moved again
static int cfg_rule_encumbered = 1, cfg_rule_exhausted = 1, cfg_rule_injured = 1, cfg_rule_carrying = 1; // what stops a trip
static char cfg_hub_icon[128] = "ico_GearItem__BedRoll"; // picture for the menu's hub entry
static int cfg_rule_ill = 1;            // illnesses stop a trip too
static float cfg_trip_wait_hours = 24.0f; // game hours between trips; 0 for no limit
static float cfg_hub_grace_hours = 2.0f;    // game hours after setting a hub in which it can be undone

static const char *key_label(int code) {
    static char buf[2][16];
    static int slot;
    char *out = buf[slot ^= 1];
    if (code == 13) snprintf(out, 16, "ENTER");
    else if (code >= 282 && code <= 293) snprintf(out, 16, "F%d", code - 281);
    else if (code >= 33 && code <= 126) snprintf(out, 16, "%c", code >= 97 && code <= 122 ? code - 32 : code);
    else snprintf(out, 16, "key %d", code);
    return out;
}

#define MAX_HOUSES 256
#define POLL_SECONDS 0.5 // wall-clock: frame rate swings wildly during loading
#define STR 128

typedef struct {
    char key[STR];          // scene save filename: unique per building
    char scene[STR];        // Unity scene to load
    char spawn[STR];        // spawn point inside the door
    char location[STR];
    char loc_id[STR];
    char trigger[STR];
    char outdoor[STR];      // outdoor scene the door is in (the region)
    TldVec3 door;           // outdoor position in front of the door
    char name[STR];
    int bed;                // 1 once a bed has been seen there, 0 if imported from the save
} House;

// Doors seen in the current outdoor scene.
typedef struct {
    char target[STR], exit[STR];
    TldVec3 pos;
    bool instanced, explored;
} Door;
#define MAX_DOORS 128
static Door g_doors[MAX_DOORS];
static int g_door_count;
static char g_doors_scene[STR];

static const TldHost *H;

// config
static char cfg_item[STR] = "GEAR_GutDried";
static char cfg_cost_name[STR] = "";
static int cfg_count = 1;
static float cfg_metres_per_hour = 500.0f;
static float cfg_min_hours = 0.25f;
static float cfg_hours_per_region = 2.0f;
static int cfg_test_mode = 0;

// state
static House g_houses[MAX_HOUSES];
static int g_count;
static char g_save[STR];
static char g_scene[STR];
static int g_scene_polls, g_bed_tries;
static bool g_scene_done;
static int g_here = -1, g_selected = -1;
static double g_last_poll;

static void *(*object_get_class)(void *);

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// A trip first passes the travel time where you stand, then loads the
// destination. Passing time first keeps it clear of the loading screen.
enum { TRIP_NONE, TRIP_PASSING_TIME, TRIP_LOADING };
static struct {
    int phase;
    int dest;
    float hours, start_clock, day_scale;
    char gear[STR];
    double phase_started;
    int stable;
    bool saw_loading;
} g_trip;

// game handles
static TldMethod *m_is_main_menu, *m_get_player_manager, *m_get_player_transform, *m_get_time_of_day;
static TldMethod *m_get_hunger, *m_get_thirst, *m_get_inventory, *m_is_outdoors, *m_load_scene;
static TldMethod *m_accelerate, *m_add_message, *m_find_object, *m_num_gear, *m_remove_gear, *m_player_dead;
static TldMethod *m_localize, *m_scene_display_name, *m_is_loading, *m_restore_in_progress;
static TldMethod *m_time_lapse_active, *m_day_number, *m_hour, *m_minutes;
static TldMethod *m_accelerate_time, *m_get_day_scale, *m_set_day_scale, *m_location_reveal;
static TldMethod *m_warning, *m_clear_warning, *m_add_message_timed, *m_get_game_object, *m_active_in_hierarchy;
static TldObject *g_hud_type;
static TldObject *g_bed_type;
static TldField *f_active_scene, *f_transition, *f_save_name;
static TldField *f_td_teleport, *f_td_spawn, *f_td_trigger, *f_td_pos, *f_td_current, *f_td_next;
static TldField *f_td_loc_id, *f_td_location, *f_td_outdoor;
static TldField *f_calories, *f_burn_walk, *f_burn_stand;
static TldField *f_thirst, *f_thirst_per_day, *f_thirst_per_liter, *f_thirst_dehydrated;
static TldField *f_door_list, *f_door_scene, *f_door_exit, *f_door_explored, *f_door_instanced;
static TldMethod *m_get_transform, *m_get_position, *m_get_name;
static TldField *f_inv_items;

// ----------------------------------------------------------------- helpers

static void copy_str(char *dst, TldObject *str) {
    char *s = H->string_utf8(str);
    snprintf(dst, STR, "%s", s ? s : "");
    free(s);
}

static void get_str_field(TldObject *obj, TldField *f, char *dst) {
    TldObject *str = NULL;
    H->get_field(obj, f, &str);
    copy_str(dst, str);
}

static void set_str_field(TldObject *obj, TldField *f, const char *value) {
    H->set_field(obj, f, *value ? H->new_string(value) : NULL);
}

static float get_float(TldObject *obj, TldField *f) {
    float v = 0;
    H->get_field(obj, f, &v);
    return v;
}

static bool call_bool(TldMethod *m, TldObject *obj, void **args) {
    TldObject *r = H->invoke(m, obj, args, NULL);
    return r && *(uint8_t *)H->unbox(r);
}

static TldField *f_hud_queue, *f_hud_elapsed;

// Shows a line at once, replacing any message still queued or on screen.
// Used for the destination picker so each key press answers immediately.
static void hud(const char *text);
static void hud_now(const char *text) {
    TldObject *queue = NULL;
    if (f_hud_queue) H->get_static(f_hud_queue, &queue);
    if (queue && object_get_class) {
        TldMethod *clear = H->find_method(object_get_class(queue), "Clear", 0);
        if (clear) H->invoke(clear, queue, NULL, NULL);
    }
    if (f_hud_elapsed) {
        float expired = 1000.0f;
        H->set_static(f_hud_elapsed, &expired);
    }
    hud(text);
}

static void hud(const char *text) {
    uint8_t high_priority = 1, ignore_overlay = 0;
    void *args[] = {H->new_string(text), &high_priority, &ignore_overlay};
    H->invoke(m_add_message, NULL, args, NULL);
}

static bool in_game(void) {
    if (call_bool(m_is_main_menu, NULL, NULL)) return false;
    TldObject *pm = H->invoke(m_get_player_manager, NULL, NULL, NULL);
    if (!pm || !H->invoke(m_get_player_transform, NULL, NULL, NULL)) return false;
    return !call_bool(m_player_dead, pm, NULL);
}

// True while a scene is loading or its saved contents are being restored.
// m_ActiveScene changes at the start of a load, long before it is done.
static bool scene_loading(void) {
    if (call_bool(m_is_loading, NULL, NULL)) return true;
    return m_restore_in_progress && call_bool(m_restore_in_progress, NULL, NULL);
}

static void static_str(TldField *f, char *dst) {
    TldObject *str = NULL;
    H->get_static(f, &str);
    copy_str(dst, str);
}

static float distance(TldVec3 a, TldVec3 b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

// ---------------------------------------------------------------- config

static void load_config(void) {
    char path[1200], line[256];
    snprintf(path, sizeof path, "%s/addons/fast-travel.cfg", H->host_dir());
    FILE *f = fopen(path, "r");
    if (!f) {
        f = fopen(path, "w");
        if (!f) return;
        fprintf(f, "# Item paid per trip (the game's internal gear name) and how many.\n");
        fprintf(f, "# cost_item=any takes one of whatever you carry the most of.\n");
        fprintf(f, "cost_item=%s\ncost_count=%d\n", cfg_item, cfg_count);
        fprintf(f, "# Travel pace. Lower means trips take longer and cost more food and water.\n");
        fprintf(f, "metres_per_hour=%.0f\n", cfg_metres_per_hour);
        fprintf(f, "# Shortest time any trip takes, in game hours.\n");
        fprintf(f, "min_hours=%.2f\n", cfg_min_hours);
        fprintf(f, "# Game hours for each region crossed on a trip to another region.\n");
        fprintf(f, "hours_per_region=%.2f\n", cfg_hours_per_region);
        fprintf(f, "# Testing: 1 lets you travel from anywhere to any visited indoor place, bed or not.\n");
        fprintf(f, "test_mode=%d\n", cfg_test_mode);
        fprintf(f, "# Keys, as UnityEngine.KeyCode numbers: 91 is [ and 93 is ].\n");
        fprintf(f, "key_next=%d\nkey_go=%d\n", cfg_key_next, cfg_key_go);
        fclose(f);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char value[STR];
        if (sscanf(line, "cost_item=%127s", value) == 1) snprintf(cfg_item, sizeof cfg_item, "%s", value);
        sscanf(line, "cost_count=%d", &cfg_count);
        sscanf(line, "metres_per_hour=%f", &cfg_metres_per_hour);
        sscanf(line, "min_hours=%f", &cfg_min_hours);
        sscanf(line, "cost_name=%127[^\r\n]", cfg_cost_name);
        sscanf(line, "hours_per_region=%f", &cfg_hours_per_region);
        sscanf(line, "test_mode=%d", &cfg_test_mode);
        sscanf(line, "key_next=%d", &cfg_key_next);
        sscanf(line, "key_go=%d", &cfg_key_go);
        sscanf(line, "key_pack_go=%d", &cfg_key_pack_go);
        sscanf(line, "picker_journal=%d", &cfg_picker_journal);
        sscanf(line, "curated_only=%d", &cfg_curated_only);
        sscanf(line, "hubs=%d", &cfg_hubs);
        sscanf(line, "hub_cooldown_days=%f", &cfg_hub_cooldown_days);
        sscanf(line, "hub_grace_hours=%f", &cfg_hub_grace_hours);
        sscanf(line, "rule_encumbered=%d", &cfg_rule_encumbered);
        sscanf(line, "rule_exhausted=%d", &cfg_rule_exhausted);
        sscanf(line, "rule_injured=%d", &cfg_rule_injured);
        sscanf(line, "rule_carrying=%d", &cfg_rule_carrying);
        sscanf(line, "rule_ill=%d", &cfg_rule_ill);
        sscanf(line, "hub_icon=%127s", cfg_hub_icon);
        sscanf(line, "trip_wait_hours=%f", &cfg_trip_wait_hours);
    }
    fclose(f);
    if (cfg_metres_per_hour < 50) cfg_metres_per_hour = 50;
    if (cfg_count < 0) cfg_count = 0;
    if (cfg_hub_cooldown_days < 0) cfg_hub_cooldown_days = 0;
}

// The name shown to the player: cost_name from the config when the gear is
// the configured cost item, else the internal name without its prefix.
static const char *gear_label(const char *gear) {
    if (*cfg_cost_name && strcmp(gear, cfg_item) == 0) return cfg_cost_name;
    return strncmp(gear, "GEAR_", 5) == 0 ? gear + 5 : gear;
}

// ------------------------------------------------------------ persistence
// One file per save slot. Empty strings are stored as "-".

static void houses_path(char *out, size_t n) {
    snprintf(out, n, "%s/addons/fast-travel-%s.tsv", H->host_dir(), *g_save ? g_save : "unknown");
}

static const char *dash(const char *s) { return *s ? s : "-"; }
static void undash(char *s) { if (strcmp(s, "-") == 0) *s = 0; }

static void save_houses(void) {
    char path[1400];
    houses_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) { H->log("fast-travel: cannot write %s", path); return; }
    for (int i = 0; i < g_count; i++) {
        House *h = &g_houses[i];
        fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%f\t%f\t%f\t%s\t%d\n", dash(h->key), dash(h->scene),
                dash(h->spawn), dash(h->location), dash(h->loc_id), dash(h->trigger), dash(h->outdoor), h->door.x,
                h->door.y, h->door.z, dash(h->name), h->bed);
    }
    fclose(f);
}

static bool parse_house(const char *line, House *h) {
    h->bed = 1; // files written before this column existed only held visited beds
    if (sscanf(line,
               "%127[^\t]\t%127[^\t]\t%127[^\t]\t%127[^\t]\t%127[^\t]\t%127[^\t]\t%127[^\t]\t%f\t%f\t%f\t%127[^\t\n]\t%d",
               h->key, h->scene, h->spawn, h->location, h->loc_id, h->trigger, h->outdoor, &h->door.x,
               &h->door.y, &h->door.z, h->name, &h->bed) < 11)
        return false;
    undash(h->key); undash(h->scene); undash(h->spawn); undash(h->location);
    undash(h->loc_id); undash(h->trigger); undash(h->outdoor); undash(h->name);
    return true;
}

static void house_display_name(House *h);

// Whether each place has somewhere to sleep, as the save file had it at
// launch (scripts/import_saves.py counts beds and loose bedrolls). The place
// the player is standing in is kept up to date by bed_watch.
static void apply_save_beds(void) {
    char path[1400], line[400];
    snprintf(path, sizeof path, "%s/addons/fast-travel-%s.beds.tsv", H->host_dir(), g_save);
    FILE *f = fopen(path, "r");
    if (!f) return;
    int with = 0, changed = 0;
    while (fgets(line, sizeof line, f)) {
        char key[STR];
        int beds = 0, rolls = 0;
        if (sscanf(line, "%127[^\t]\t%d\t%d", key, &beds, &rolls) != 3) continue;
        for (int i = 0; i < g_count; i++) {
            if (strcmp(g_houses[i].key, key) != 0) continue;
            int has = beds + rolls > 0;
            changed += g_houses[i].bed != has;
            g_houses[i].bed = has;
            with += has;
        }
    }
    fclose(f);
    if (changed) save_houses();
    H->log("fast-travel: the save has a bed or bedroll in %d of %d known place(s)", with, g_count);
}

static void load_houses(void) {
    g_count = 0;
    g_here = g_selected = -1;
    char path[1400], line[1400];
    houses_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (f) {
        while (g_count < MAX_HOUSES && fgets(line, sizeof line, f)) {
            House h = {0};
            if (!parse_house(line, &h)) continue;
            // The same place twice: keep one, preferring the copy that says
            // where the place is.
            int twin = -1;
            for (int i = 0; i < g_count && twin < 0; i++)
                if (strcmp(g_houses[i].key, h.key) == 0) twin = i;
            if (twin < 0) g_houses[g_count++] = h;
            else if (!*g_houses[twin].outdoor && *h.outdoor) g_houses[twin] = h;
        }
        fclose(f);
    }
    // Places the launcher read out of the save file (scripts/import_saves.py).
    int imported = 0;
    snprintf(path, sizeof path, "%s/addons/fast-travel-%s.import.tsv", H->host_dir(), g_save);
    f = fopen(path, "r");
    if (f) {
        while (g_count < MAX_HOUSES && fgets(line, sizeof line, f)) {
            House h = {0};
            if (!parse_house(line, &h)) continue;
            bool known = false;
            for (int i = 0; i < g_count && !known; i++) known = strcmp(g_houses[i].key, h.key) == 0;
            if (known) continue;
            house_display_name(&h);
            g_houses[g_count++] = h;
            imported++;
        }
        fclose(f);
    }
    if (imported) save_houses();
    H->log("fast-travel: %d place(s) known for save %s, %d new from the save file", g_count, g_save, imported);
    apply_save_beds();
}

// --------------------------------------------------------- scene tracking

static bool scene_has_bed(void) {
    void *args[] = {g_bed_type};
    return H->invoke(m_find_object, NULL, args, NULL) != NULL;
}

static void house_display_name(House *h) {
    // The game's own name for the scene, when it has one.
    if (m_scene_display_name) {
        void *args[] = {H->new_string(h->scene)};
        char text[STR];
        copy_str(text, H->invoke(m_scene_display_name, NULL, args, NULL));
        if (*text && strcmp(text, h->scene) != 0) { snprintf(h->name, STR, "%s", text); return; }
    }
    const char *ids[] = {h->loc_id, h->location};
    for (int i = 0; i < 2 && m_localize; i++) {
        if (!*ids[i]) continue;
        void *args[] = {H->new_string(ids[i])};
        char text[STR];
        copy_str(text, H->invoke(m_localize, NULL, args, NULL));
        if (*text && strcmp(text, ids[i]) != 0) { snprintf(h->name, STR, "%s", text); return; }
    }
    snprintf(h->name, STR, "%s", h->scene);
}

// Reads a managed List<T>: returns the count and points items at the elements.
static int list_items(TldObject *list, void ***items) {
    if (!list) return 0;
    void *klass = object_get_class(list);
    TldField *f_items = H->find_field(klass, "_items"), *f_size = H->find_field(klass, "_size");
    if (!f_items || !f_size) return 0;
    void *array = NULL;
    int32_t size = 0;
    H->get_field(list, f_items, &array);
    H->get_field(list, f_size, &size);
    if (!array) return 0;
    *items = (void **)((char *)array + 0x20); // managed array header is 32 bytes
    return size;
}

static const Door *find_door(const char *target, TldVec3 near) {
    const Door *best = NULL;
    float best_d = 1e9f;
    for (int i = 0; i < g_door_count; i++) {
        if (strcmp(g_doors[i].target, target) != 0) continue;
        float d = distance(g_doors[i].pos, near);
        if (d < best_d) { best_d = d; best = &g_doors[i]; }
    }
    return best;
}

// Outdoors: read every door in the scene. Doors the save marks as explored
// become destinations, so places visited before the addon was installed
// count. Instanced interiors (one scene reused by several buildings) are
// skipped because their save file name is only known after walking in.
static TldMethod *m_find_object_inactive;
static TldObject *g_map_type_for_icons;

// Puts a building icon on the map for each known place behind a door in this
// outdoor scene, the way the game does when it marks a door explored. Done
// once per place per save; the list of those done is kept beside the houses.
static TldMethod *m_map_add_load_scene;
static char g_icons_done[8192];
static char g_icons_save[STR];

static void icons_path(char *out, size_t n) { snprintf(out, n, "%s/addons/fast-travel-%s.icons", H->host_dir(), g_save); }

static void add_map_icons(void) {
    if (!m_find_object_inactive || !m_map_add_load_scene || !g_map_type_for_icons) return;
    char path[1200];
    if (strcmp(g_icons_save, g_save) != 0) {
        snprintf(g_icons_save, STR, "%s", g_save);
        g_icons_done[0] = 0;
        icons_path(path, sizeof path);
        FILE *f = fopen(path, "r");
        if (f) { size_t n = fread(g_icons_done, 1, sizeof g_icons_done - 1, f); g_icons_done[n] = 0; fclose(f); }
    }
    TldObject *map = NULL;
    for (int i = 0; i < g_count; i++) {
        House *h = &g_houses[i];
        if (strcmp(h->outdoor, g_scene) != 0) continue;
        char tag[STR + 2];
        snprintf(tag, sizeof tag, "%s\n", h->key);
        if (strstr(g_icons_done, tag)) continue;
        if (!map) {
            int include_inactive = 1;
            void *find_args[] = {g_map_type_for_icons, &include_inactive};
            map = H->invoke(m_find_object_inactive, NULL, find_args, NULL);
            if (!map) return; // the map screen does not exist yet; try again later
        }
        TldVec3 pos = h->door;
        uint8_t name_known = 1;
        bool threw = false;
        void *args[] = {H->new_string(h->scene), &pos, &name_known};
        H->invoke(m_map_add_load_scene, map, args, &threw);
        H->log("fast-travel: map icon for %s %s", h->name, threw ? "FAILED" : "added");
        if (threw || strlen(g_icons_done) + strlen(tag) >= sizeof g_icons_done) continue;
        strcat(g_icons_done, tag);
        icons_path(path, sizeof path);
        FILE *f = fopen(path, "w");
        if (f) { fputs(g_icons_done, f); fclose(f); }
    }
}

// Buildings with a scene of their own (Camp Office, Quonset and the like).
// The launcher lists those the save has visited and the save's map icons;
// the game gives a scene's name id, the matching icon gives its region and
// its place on the map, and the map turns that into a place on the ground.
static TldMethod *m_loc_id_for_scene, *m_world_to_map;
static char g_named_save[STR];

static bool world_to_map(TldObject *map, const char *region, float wx, float wz, float *mx, float *my) {
    TldVec3 world = {wx, 0.0f, wz};
    bool threw = false;
    void *args[] = {H->new_string(region), &world};
    TldObject *boxed = H->invoke(m_world_to_map, map, args, &threw);
    if (threw || !boxed) return false;
    TldVec3 m = *(TldVec3 *)H->unbox(boxed);
    *mx = m.x;
    *my = m.y;
    return true;
}

// Turns a place on a region's map into a place on the ground. The game's
// ground-to-map conversion is a turn, a scale and a shift, so three sample
// points give enough to run it backwards.
static bool map_to_world(TldObject *map, const char *region, float mx, float my, TldVec3 *out) {
    float ox, oy, ax, ay, bx, by;
    if (!world_to_map(map, region, 0.0f, 0.0f, &ox, &oy) || !world_to_map(map, region, 1000.0f, 0.0f, &ax, &ay) ||
        !world_to_map(map, region, 0.0f, 1000.0f, &bx, &by))
        return false;
    ax = (ax - ox) / 1000.0f; ay = (ay - oy) / 1000.0f;
    bx = (bx - ox) / 1000.0f; by = (by - oy) / 1000.0f;
    float det = ax * by - ay * bx;
    if (fabsf(det) < 1e-9f) return false;
    float px = mx - ox, py = my - oy;
    out->x = (px * by - py * bx) / det;
    out->y = 0.0f;
    out->z = (ax * py - ay * px) / det;
    float cx, cy; // check by converting back
    return world_to_map(map, region, out->x, out->z, &cx, &cy) && fabsf(cx - mx) < 2.0f && fabsf(cy - my) < 2.0f;
}

// Buildings whose map icon is named differently from the building itself.
// More can be added in addons/fast-travel-links.txt, one "Scene=IconId" a line.
static const char *const LINKS[][2] = {
    {"SafeHouseA", "GAMEPLAY_TrappersHomestead"},
    {"RadioControlHut", "GAMEPLAY_RuralRadioTower"},
    {"WhalingWarehouseA", "GAMEPLAY_WhalingStation"},
};

static bool linked_icon(const char *scene, char *out) {
    char path[1400], line[300];
    snprintf(path, sizeof path, "%s/addons/fast-travel-links.txt", H->host_dir());
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char a[STR], b[STR];
            if (line[0] == '#' || sscanf(line, " %127[^= \t] = %127[^ \t\r\n]", a, b) != 2) continue;
            if (strcmp(a, scene) == 0) { snprintf(out, STR, "%s", b); fclose(f); return true; }
        }
        fclose(f);
    }
    for (size_t i = 0; i < sizeof LINKS / sizeof LINKS[0]; i++) {
        if (strcmp(LINKS[i][0], scene) == 0) { snprintf(out, STR, "%s", LINKS[i][1]); return true; }
    }
    return false;
}

static const char *curated_region_of_scene(const char *scene);
static void place_unplaced(void);

static void merge_named_scenes(void) {
    if (strcmp(g_named_save, g_save) == 0) return;
    if (!m_loc_id_for_scene || !m_world_to_map || !m_find_object_inactive || !g_map_type_for_icons) return;
    int include_inactive = 1;
    void *find_args[] = {g_map_type_for_icons, &include_inactive};
    TldObject *map = H->invoke(m_find_object_inactive, NULL, find_args, NULL);
    if (!map) return; // the map screen does not exist yet; try again later
    snprintf(g_named_save, STR, "%s", g_save);

    char path[1400];
    snprintf(path, sizeof path, "%s/addons/fast-travel-%s.scenes2.tsv", H->host_dir(), g_save);
    FILE *f = fopen(path, "r");
    if (!f) return;
    static char scenes[128][STR];
    static struct { char region[STR], loc[STR]; float x, y; } icons[1024];
    int scene_count = 0, icon_count = 0, added = 0;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == 'S' && scene_count < 128) {
            if (sscanf(line, "S\t%127[^\t\n]", scenes[scene_count]) == 1) scene_count++;
        } else if (line[0] == 'I' && icon_count < 1024) {
            if (sscanf(line, "I\t%127[^\t]\t%127[^\t]\t%f\t%f", icons[icon_count].region, icons[icon_count].loc,
                       &icons[icon_count].x, &icons[icon_count].y) == 4)
                icon_count++;
        }
    }
    fclose(f);
    // An earlier build stored nonsense positions for these; take them out.
    int purged = 0;
    for (int i = g_count - 1; i >= 0; i--) {
        if (fabsf(g_houses[i].door.x) < 20000.0f && fabsf(g_houses[i].door.z) < 20000.0f) continue;
        g_houses[i] = g_houses[--g_count];
        purged++;
    }
    if (purged) { g_here = g_selected = -1; H->log("fast-travel: removed %d place(s) with a bad position", purged); }
    for (int s = 0; s < scene_count && g_count < MAX_HOUSES; s++) {
        bool known = false;
        for (int i = 0; i < g_count && !known; i++) known = strcmp(g_houses[i].key, scenes[s]) == 0;
        if (known) continue;
        char loc[STR];
        void *loc_args[] = {H->new_string(scenes[s])};
        copy_str(loc, H->invoke(m_loc_id_for_scene, NULL, loc_args, NULL));
        // The icon carries the same name id as the scene, or a different id
        // that reads the same on screen ("Camp Office").
        House named = {0};
        snprintf(named.scene, STR, "%s", scenes[s]);
        house_display_name(&named);
        int hit = -1;
        char link[STR];
        if (linked_icon(scenes[s], link)) {
            for (int i = 0; i < icon_count && hit < 0; i++) {
                if (strcmp(icons[i].loc, link) == 0) hit = i;
            }
        }
        for (int i = 0; i < icon_count && hit < 0; i++) {
            if (*loc && strcmp(icons[i].loc, loc) == 0) hit = i;
        }
        // By name only when exactly one icon in the whole save reads that
        // way; "Cave" or "Trailer" could be any of several.
        int by_name = -1, name_hits = 0;
        for (int i = 0; i < icon_count && hit < 0 && m_localize; i++) {
            char text[STR];
            void *text_args[] = {H->new_string(icons[i].loc)};
            copy_str(text, H->invoke(m_localize, NULL, text_args, NULL));
            if (*text && strcasecmp(text, named.name) == 0) { by_name = i; name_hits++; }
        }
        if (hit < 0 && name_hits == 1) hit = by_name;
        if (hit < 0) {
            // No icon to place it by. If the curated list names this scene,
            // its region comes from there and the position stays unknown.
            // Otherwise it is kept with no region: test mode lists it under
            // "Other Places", and walking in later fills the region in.
            const char *region = curated_region_of_scene(scenes[s]);
            bool unplaced = !region;
            if (unplaced) region = "";
            House h = {0};
            snprintf(h.key, STR, "%s", scenes[s]);
            snprintf(h.scene, STR, "%s", scenes[s]);
            snprintf(h.outdoor, STR, "%s", region);
            house_display_name(&h);
            g_houses[g_count++] = h;
            added++;
            if (unplaced) H->log("fast-travel: %s (%s) was visited in this save but has no map icon; kept with no region", h.name, h.scene);
            else H->log("fast-travel: %s (%s) is on the curated list and was visited in this save; placed in %s", h.name, h.scene, region);
            continue;
        }
        TldVec3 world = {0};
        if (!map_to_world(map, icons[hit].region, icons[hit].x, icons[hit].y, &world)) {
            H->log("fast-travel: %s: no ground position for its icon in %s, left out", scenes[s], icons[hit].region);
            continue;
        }
        House h = {0};
        snprintf(h.key, STR, "%s", scenes[s]);
        snprintf(h.scene, STR, "%s", scenes[s]);
        snprintf(h.outdoor, STR, "%s", icons[hit].region);
        h.door = world;
        house_display_name(&h);
        g_houses[g_count++] = h;
        added++;
        H->log("fast-travel: %s (%s) found through its map icon in %s at %.0f, %.0f", h.name, h.scene, h.outdoor, world.x, world.z);
    }
    if (added || purged) save_houses();
    H->log("fast-travel: %d named building(s) added from the save's map, %d now known", added, g_count);
    if (added) apply_save_beds();
}

static void scan_doors(void) {
    TldObject *list = NULL;
    void **items = NULL;
    H->get_static(f_door_list, &list);
    int n = list_items(list, &items);

    snprintf(g_doors_scene, STR, "%s", g_scene);
    g_door_count = 0;
    int added = 0;
    bool changed = false;
    for (int i = 0; i < n && g_door_count < MAX_DOORS; i++) {
        TldObject *ls = items[i];
        if (!ls) continue;
        Door d = {0};
        get_str_field(ls, f_door_scene, d.target);
        if (!*d.target) continue;
        void *args[] = {H->new_string(d.target)};
        if (call_bool(m_is_outdoors, NULL, args)) continue; // a region transition, not a building
        bool threw = false;
        TldObject *go = H->invoke(m_get_game_object, ls, NULL, &threw);
        if (!go || !call_bool(m_active_in_hierarchy, go, NULL)) {
            // An earlier build imported these; take them back out.
            for (int h = 0; h < g_count; h++) {
                if (g_houses[h].bed || strcmp(g_houses[h].key, d.target) != 0) continue;
                H->log("fast-travel: %s is behind a disabled door, removed", g_houses[h].name);
                g_houses[h] = g_houses[--g_count];
                g_selected = g_here = -1;
                changed = true;
                break;
            }
            continue;
        }
        TldObject *t = H->invoke(m_get_transform, ls, NULL, &threw);
        TldObject *pos = t ? H->invoke(m_get_position, t, NULL, &threw) : NULL;
        if (!pos) continue;
        d.pos = *(TldVec3 *)H->unbox(pos);
        get_str_field(ls, f_door_exit, d.exit);
        uint8_t flag = 0;
        H->get_field(ls, f_door_explored, &flag);
        d.explored = flag;
        flag = 0;
        H->get_field(ls, f_door_instanced, &flag);
        d.instanced = flag;
        g_doors[g_door_count++] = d;

        // Fill in the spawn point of a place we already know.
        House *known = NULL;
        for (int h = 0; h < g_count && !known; h++) {
            House *c = &g_houses[h];
            if (strcmp(c->scene, d.target) != 0) continue;
            // A place known only from the save has no region yet: this door
            // says where it is.
            if (!*c->outdoor && !d.instanced && d.explored) {
                snprintf(c->outdoor, STR, "%s", g_scene);
                c->door = d.pos;
                changed = true;
                H->log("fast-travel: %s is in %s", c->key, g_scene);
                known = c;
                continue;
            }
            if (strcmp(c->outdoor, g_scene) != 0) continue;
            if (d.instanced && distance(c->door, d.pos) > 25.0f) continue;
            known = c;
        }
        if (known) {
            if (!*known->spawn && *d.exit) { snprintf(known->spawn, STR, "%s", d.exit); changed = true; }
            continue;
        }
        if (!d.explored || d.instanced || !*d.exit || g_count >= MAX_HOUSES) continue;

        House h = {0};
        snprintf(h.key, STR, "%s", d.target);
        snprintf(h.scene, STR, "%s", d.target);
        snprintf(h.spawn, STR, "%s", d.exit);
        snprintf(h.outdoor, STR, "%s", g_scene);
        h.door = d.pos;
        house_display_name(&h);
        g_houses[g_count++] = h;
        added++;
        H->log("fast-travel: imported %s (%s) from the save, exit %s", h.name, h.scene, h.spawn);
    }
    if (added || changed) save_houses();
    if (added) {
        char msg[160];
        snprintf(msg, sizeof msg, "Fast travel: %d visited place%s added from this region", added, added == 1 ? "" : "s");
        hud(msg);
    }
    add_map_icons();
}

// An imported place turned out to have no bed: it is not a safe house.

// Called once the player has settled in an indoor scene with a bed.
static bool is_destination(const House *h);
static void load_hubs(void);
static void resume_trip(void);
static const char *place_label(const House *h);
static bool place_discovered(const House *h);
static int curated_index(const House *h);

static void outdoor_watch(void);
static bool is_outdoor_place(const House *h);
static char g_arrived_key[STR]; // the place a trip of ours last put us in

static void record_safe_house(bool has_bed) {
    TldObject *td = NULL;
    H->get_static(f_transition, &td);
    if (!td) { H->log("fast-travel: no scene transition data, cannot record %s", g_scene); return; }

    House now = {0};
    snprintf(now.scene, STR, "%s", g_scene);
    get_str_field(td, f_td_next, now.key);
    if (!*now.key) snprintf(now.key, STR, "%s", g_scene);
    get_str_field(td, f_td_spawn, now.spawn);
    get_str_field(td, f_td_location, now.location);
    get_str_field(td, f_td_loc_id, now.loc_id);
    get_str_field(td, f_td_trigger, now.trigger);
    get_str_field(td, f_td_outdoor, now.outdoor);
    H->get_field(td, f_td_pos, &now.door);

    // The game clears the spawn point after using it; the door we came
    // through still has it.
    if (!*now.spawn && strcmp(g_doors_scene, now.outdoor) == 0) {
        const Door *d = find_door(now.scene, now.door);
        if (d) snprintf(now.spawn, STR, "%s", d->exit);
    }

    for (int i = 0; i < g_count; i++) {
        House *h = &g_houses[i];
        if (strcmp(h->key, now.key) != 0) continue;
        g_here = i;
        bool changed = (has_bed && !h->bed) || (!*h->spawn && *now.spawn);
        if (!*h->outdoor && *now.outdoor && strcmp(g_arrived_key, h->key) != 0) {
            // Known only from the save until now: this visit says where it is.
            snprintf(h->outdoor, STR, "%s", now.outdoor);
            h->door = now.door;
            if (!*h->location) snprintf(h->location, STR, "%s", now.location);
            if (!*h->loc_id) snprintf(h->loc_id, STR, "%s", now.loc_id);
            if (!*h->trigger) snprintf(h->trigger, STR, "%s", now.trigger);
            changed = true;
            H->log("fast-travel: %s is in %s", h->key, h->outdoor);
        }
        if (has_bed) h->bed = 1;
        if (!*h->spawn) snprintf(h->spawn, STR, "%s", now.spawn);
        if (changed) save_houses();
        return;
    }
    if (g_count >= MAX_HOUSES) return;
    now.bed = has_bed;
    house_display_name(&now);
    g_houses[g_count] = now;
    g_here = g_count++;
    save_houses();

    char msg[256];
    // Only a place fast travel serves is announced.
    if (cfg_hubs) {
        H->log("fast-travel: entered %s (%s, in %s)", now.name, now.scene, now.outdoor);
    } else if (is_destination(&now) && place_discovered(&now)) {
        snprintf(msg, sizeof msg, "Fast travel location discovered: %s", now.name);
        hud(msg);
    } else {
        H->log("fast-travel: %s (%s, in %s) %s", now.name, now.scene, now.outdoor,
               has_bed ? "has a bed but is not on the curated list" : "has no bed and is not on the curated list");
    }
    H->log("fast-travel: recorded key=%s scene=%s spawn=%s location=%s loc_id=%s outdoor=%s door=%.0f,%.0f,%.0f",
           now.key, now.scene, now.spawn, now.location, now.loc_id, now.outdoor, now.door.x, now.door.y, now.door.z);
}

static void poll_scene(void) {
    if (!in_game()) { g_scene[0] = 0; g_here = -1; return; }

    char save[STR];
    static_str(f_save_name, save);
    if (strcmp(save, g_save) != 0) {
        snprintf(g_save, STR, "%s", save);
        load_houses();
        place_unplaced();
        load_hubs();
        resume_trip();
        g_scene[0] = 0;
    }
    if (!scene_loading()) merge_named_scenes();

    char scene[STR];
    static_str(f_active_scene, scene);
    if (!*scene) return;
    if (strcmp(scene, g_scene) != 0) {
        snprintf(g_scene, STR, "%s", scene);
        g_scene_polls = g_bed_tries = 0;
        g_scene_done = false;
        g_here = g_selected = -1;
        return;
    }
    if (scene_loading()) { if (g_scene_polls > 0) g_scene_polls = 0; return; }
    if (g_scene_done || ++g_scene_polls < 4) return; // let the scene settle for ~2 s

    void *args[] = {H->new_string(g_scene)};
    if (call_bool(m_is_outdoors, NULL, args)) {
        // Doors load in as you move around, so keep rescanning (~every 10 s).
        g_arrived_key[0] = 0; // outside again: the next way in is a real door
        scan_doors();
        g_scene_polls = -16;
        return;
    }
    // Every interior entered is recorded as visited. Whether it has a bed is
    // noted but decides nothing.
    bool has_bed = scene_has_bed();
    g_scene_done = true;
    record_safe_house(has_bed);
}

// ------------------------------------------------------------------ trips

typedef struct {
    float metres, hours;
    float kcal_need, kcal_have;
    float litres_need;
    bool short_food, short_water;
} TripPlan;

// How the regions join up, by outdoor scene name. A step is half a region:
// two regions that touch are 2 steps apart, and a transition zone sits 1 step
// from each region it connects.
static const char *const REGIONS[] = {
    "LakeRegion", "CoastalRegion", "RuralRegion", "MarshRegion", "TracksRegion", "WhalingStationRegion",
    "CrashMountainRegion", "MountainTownRegion", "RiverValleyRegion", "CanneryRegion", "AshCanyonRegion",
    "BlackrockRegion", "RavineTransitionZone", "DamTransitionZone", "HighwayTransitionZone", "MineTransitionZone",
    "CanyonRoadTransitionZone", "BlackrockTransitionZone", "LongRailTransitionZone", "HubRegion", "AirfieldRegion",
    "MiningRegion", "MountainPassRegion",
};
enum { REGION_COUNT = sizeof REGIONS / sizeof REGIONS[0], FAR = 1000 };
static const struct { const char *a, *b; int steps; } REGION_LINKS[] = {
    {"LakeRegion", "MarshRegion", 2}, {"MarshRegion", "TracksRegion", 2}, {"LakeRegion", "MountainTownRegion", 2},
    {"MarshRegion", "MountainTownRegion", 2}, {"MountainTownRegion", "RiverValleyRegion", 2},
    {"RuralRegion", "CrashMountainRegion", 2}, {"CrashMountainRegion", "AshCanyonRegion", 2},
    {"LakeRegion", "RavineTransitionZone", 1}, {"RavineTransitionZone", "CoastalRegion", 1},
    {"RavineTransitionZone", "CanneryRegion", 1}, {"LakeRegion", "DamTransitionZone", 1},
    {"DamTransitionZone", "RuralRegion", 1}, {"CoastalRegion", "HighwayTransitionZone", 1},
    {"HighwayTransitionZone", "WhalingStationRegion", 1}, {"CoastalRegion", "MineTransitionZone", 1},
    {"MineTransitionZone", "RuralRegion", 1}, {"RuralRegion", "CanyonRoadTransitionZone", 1},
    {"CanyonRoadTransitionZone", "BlackrockTransitionZone", 1}, {"BlackrockTransitionZone", "BlackrockRegion", 1},
    {"TracksRegion", "LongRailTransitionZone", 1}, {"LongRailTransitionZone", "HubRegion", 1},
    {"HubRegion", "AirfieldRegion", 2}, {"HubRegion", "MiningRegion", 2}, {"HubRegion", "MountainPassRegion", 2},
};
static const char *const REGION_ALIASES[][2] = {
    {"BlackrockPrisonSurvivalZone", "BlackrockRegion"}, {"DamCaveTransitionZone", "DamTransitionZone"},
    {"DamRiverTransitionZoneB", "DamTransitionZone"}, {"HighwayMineTransitionZone", "HighwayTransitionZone"},
};

static int region_index(const char *name) {
    for (size_t i = 0; i < sizeof REGION_ALIASES / sizeof REGION_ALIASES[0]; i++) {
        if (strcmp(REGION_ALIASES[i][0], name) == 0) name = REGION_ALIASES[i][1];
    }
    for (int i = 0; i < REGION_COUNT; i++) {
        if (strcmp(REGIONS[i], name) == 0) return i;
    }
    return -1;
}

// Steps between two outdoor scenes; -1 when either is not in the table.
static int region_steps(const char *from, const char *to) {
    static int d[REGION_COUNT][REGION_COUNT];
    static bool ready;
    if (!ready) {
        ready = true;
        for (int i = 0; i < REGION_COUNT; i++) {
            for (int j = 0; j < REGION_COUNT; j++) d[i][j] = i == j ? 0 : FAR;
        }
        for (size_t l = 0; l < sizeof REGION_LINKS / sizeof REGION_LINKS[0]; l++) {
            int a = region_index(REGION_LINKS[l].a), b = region_index(REGION_LINKS[l].b);
            if (a >= 0 && b >= 0) d[a][b] = d[b][a] = REGION_LINKS[l].steps;
        }
        for (int k = 0; k < REGION_COUNT; k++) {
            for (int i = 0; i < REGION_COUNT; i++) {
                for (int j = 0; j < REGION_COUNT; j++) {
                    if (d[i][k] + d[k][j] < d[i][j]) d[i][j] = d[i][k] + d[k][j];
                }
            }
        }
    }
    int a = region_index(from), b = region_index(to);
    return a < 0 || b < 0 || d[a][b] >= FAR ? -1 : d[a][b];
}

static TripPlan plan_trip(const House *from, const House *to) {
    TripPlan p = {0};
    if (strcmp(from->outdoor, to->outdoor) == 0) {
        // A place known only from the save's record has no position: charge
        // it as half a region.
        bool placed = (from->door.x != 0.0f || from->door.z != 0.0f) && (to->door.x != 0.0f || to->door.z != 0.0f);
        p.metres = placed ? distance(from->door, to->door) : 0.0f;
        p.hours = fmaxf(placed ? p.metres / cfg_metres_per_hour : 0.5f * cfg_hours_per_region, cfg_min_hours);
    } else {
        // Another region: a set number of hours for each region crossed.
        // A pair the table does not know counts as two regions.
        int steps = region_steps(from->outdoor, to->outdoor);
        if (steps < 0) steps = 4;
        p.hours = fmaxf(steps * 0.5f * cfg_hours_per_region, cfg_min_hours);
    }

    TldObject *hunger = H->invoke(m_get_hunger, NULL, NULL, NULL);
    if (hunger) {
        p.kcal_need = p.hours * get_float(hunger, f_burn_walk);
        p.kcal_have = get_float(hunger, f_calories);
        p.short_food = p.kcal_have < p.kcal_need;
    }
    TldObject *thirst = H->invoke(m_get_thirst, NULL, NULL, NULL);
    if (thirst) {
        float gain = p.hours / 24.0f * get_float(thirst, f_thirst_per_day);
        float per_litre = get_float(thirst, f_thirst_per_liter);
        if (per_litre > 0) p.litres_need = gain / per_litre;
        p.short_water = get_float(thirst, f_thirst) + gain >= get_float(thirst, f_thirst_dehydrated);
    }
    return p;
}

// Finds the first instance field of a class with the given type name, and
// logs the fields it saw when there is none.
static TldField *field_of_type(TldClass *klass, const char *type_name) {
    void *(*get_fields)(void *, void **) = H->il2cpp_symbol("il2cpp_class_get_fields");
    void *(*field_type)(void *) = H->il2cpp_symbol("il2cpp_field_get_type");
    const char *(*field_name)(void *) = H->il2cpp_symbol("il2cpp_field_get_name");
    char *(*type_get_name)(void *) = H->il2cpp_symbol("il2cpp_type_get_name");
    void (*il2cpp_free)(void *) = H->il2cpp_symbol("il2cpp_free");
    if (!get_fields || !field_type || !field_name || !type_get_name || !il2cpp_free) return NULL;
    void *it = NULL, *f, *found = NULL;
    char seen[600] = "";
    while ((f = get_fields(klass, &it))) {
        char *t = type_get_name(field_type(f));
        if (!found && strcmp(t, type_name) == 0) found = f;
        strlcat(seen, t, sizeof seen);
        strlcat(seen, " ", sizeof seen);
        strlcat(seen, field_name(f), sizeof seen);
        strlcat(seen, "; ", sizeof seen);
        il2cpp_free(t);
    }
    if (!found) H->log("fast-travel: no %s field among: %s", type_name, seen);
    return found;
}

// The gear name a trip costs. "any" resolves to whatever the player carries
// the most of. Returns false when nothing can pay.
static bool cost_item(char *gear) {
    if (strcmp(cfg_item, "any") != 0) { snprintf(gear, STR, "%s", cfg_item); return true; }
    TldObject *inv = H->invoke(m_get_inventory, NULL, NULL, NULL), *list = NULL;
    if (!inv) return false;
    H->get_field(inv, f_inv_items, &list);
    void **items = NULL;
    int n = list_items(list, &items);

    const char *(*class_name)(void *) = H->il2cpp_symbol("il2cpp_class_get_name");
    if (!class_name) return false;
    void *(*element_class)(void *) = H->il2cpp_symbol("il2cpp_class_get_element_class");
    int (*element_size)(void *) = H->il2cpp_symbol("il2cpp_array_element_size");
    size_t (*field_offset)(void *) = H->il2cpp_symbol("il2cpp_field_get_offset");
    if (!element_class || !element_size || !field_offset || n <= 0) return false;

    // The list's backing array holds either object references or small
    // structs laid out inline, one of whose fields is the GearItem.
    void *array = (char *)items - 0x20;
    void *elem_klass = element_class(object_get_class(array));
    int stride = element_size(object_get_class(array));
    size_t gear_at = 0;
    bool inline_structs = strcmp(class_name(elem_klass), "GearItem") != 0 && stride > 8;
    if (inline_structs) {
        TldField *f = field_of_type(elem_klass, "GearItem");
        if (!f) return false;
        gear_at = field_offset(f) - 0x10; // struct fields are reported with an object header
    }

    static char names[200][STR];
    int counts[200] = {0}, kinds = 0, best = -1;
    TldField *f_gear = NULL;
    for (int i = 0; i < n; i++) {
        char *slot = (char *)items + (size_t)i * (size_t)stride;
        TldObject *gi = *(void **)(slot + gear_at);
        if (!gi) continue;
        if (!inline_structs && strcmp(class_name(object_get_class(gi)), "GearItem") != 0) {
            TldObject *wrapper = gi;
            if (!f_gear) f_gear = field_of_type(object_get_class(wrapper), "GearItem");
            if (!f_gear) return false;
            gi = NULL;
            H->get_field(wrapper, f_gear, &gi);
            if (!gi) continue;
        }
        char name[STR];
        copy_str(name, H->invoke(m_get_name, gi, NULL, NULL));
        if (!*name) continue;
        int k = 0;
        while (k < kinds && strcmp(names[k], name) != 0) k++;
        if (k == kinds) {
            if (kinds == 200) continue;
            snprintf(names[kinds++], STR, "%s", name);
        }
        counts[k]++;
        if (best < 0 || counts[k] > counts[best]) best = k;
    }
    if (best < 0) return false;
    snprintf(gear, STR, "%s", names[best]);
    return true;
}

static int items_held(const char *gear) {
    TldObject *inv = H->invoke(m_get_inventory, NULL, NULL, NULL);
    if (!inv) return 0;
    void *args[] = {H->new_string(gear)};
    TldObject *r = H->invoke(m_num_gear, inv, args, NULL);
    return r ? *(int32_t *)H->unbox(r) : 0;
}

// Where a trip starts. Normally the safe house you are in; in test mode,
// wherever you stand.
// ------------------------------------------------------------------- hubs
//
// With hubs=1 the player chooses the places fast travel connects: one hub in
// each region, set from inside the place. A region's hub can be moved, but
// only after a cooldown, so it can't follow the player around. Kept per save.

typedef struct {
    char region[STR], key[STR];
    float set_at; // game clock, in hours, when it was set
    char prev_key[STR]; // the hub this one replaced, for an undo; empty when there was none
    float prev_set_at;
} Hub;
#define MAX_HUBS 64
static Hub g_hubs[MAX_HUBS];
static int g_hub_count;
static float game_clock(void);

static void hubs_path(char *out, size_t n) {
    snprintf(out, n, "%s/addons/fast-travel-%s.hubs.tsv", H->host_dir(), *g_save ? g_save : "unknown");
}

// When the last trip in this save ended, on the game clock in hours; below
// zero when there has been none. Kept in its own file beside the hubs.
static float g_last_trip = -1.0f;

static void last_trip_path(char *out, size_t n) {
    snprintf(out, n, "%s/addons/fast-travel-%s.lasttrip.txt", H->host_dir(), *g_save ? g_save : "unknown");
}

static void load_last_trip(void) {
    char path[1200];
    g_last_trip = -1.0f;
    last_trip_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fscanf(f, "%f", &g_last_trip) != 1) g_last_trip = -1.0f;
    fclose(f);
}

static void save_last_trip(float clock) {
    char path[1200];
    g_last_trip = clock;
    last_trip_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%.3f\n", clock); fclose(f); }
}

// Game hours until the next trip is allowed; 0 when one is allowed now. An
// older save loaded after the trip has a clock before it: that trip never
// happened there, so it does not count.
static float trip_wait_left(void) {
    if (cfg_trip_wait_hours <= 0.0f || g_last_trip < 0.0f) return 0.0f;
    float since = game_clock() - g_last_trip;
    if (since < 0.0f) return 0.0f;
    return fmaxf(cfg_trip_wait_hours - since, 0.0f);
}

static void load_hubs(void) {
    char path[1200], line[600];
    load_last_trip();
    g_hub_count = 0;
    hubs_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (g_hub_count < MAX_HUBS && fgets(line, sizeof line, f)) {
        Hub *h = &g_hubs[g_hub_count];
        memset(h, 0, sizeof *h);
        if (sscanf(line, "%127[^\t]\t%127[^\t]\t%f\t%127[^\t]\t%f", h->region, h->key, &h->set_at, h->prev_key, &h->prev_set_at) < 3) continue;
        undash(h->prev_key);
        g_hub_count++;
    }
    fclose(f);
    H->log("fast-travel: %d hub(s) set in this save", g_hub_count);
}

static void save_hubs(void) {
    char path[1200];
    hubs_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) { H->log("fast-travel: could not write %s", path); return; }
    for (int i = 0; i < g_hub_count; i++)
        fprintf(f, "%s\t%s\t%.2f\t%s\t%.2f\n", g_hubs[i].region, g_hubs[i].key, g_hubs[i].set_at, dash(g_hubs[i].prev_key), g_hubs[i].prev_set_at);
    fclose(f);
}

// The region a place's hub belongs to. The prison's yard is its own outdoor
// scene but is part of Blackrock.
static const char *hub_region(const House *h) {
    return strcmp(h->outdoor, "BlackrockPrisonSurvivalZone") == 0 ? "BlackrockRegion" : h->outdoor;
}

static Hub *hub_of_region(const char *region) {
    for (int i = 0; i < g_hub_count; i++)
        if (strcmp(g_hubs[i].region, region) == 0) return &g_hubs[i];
    return NULL;
}

static bool is_hub(const House *h) {
    Hub *hub = *h->outdoor ? hub_of_region(hub_region(h)) : NULL;
    return hub && strcmp(hub->key, h->key) == 0;
}

// The known place that is the region's hub, or -1.
static int hub_house(const char *region) {
    Hub *hub = hub_of_region(region);
    if (!hub) return -1;
    for (int i = 0; i < g_count; i++)
        if (strcmp(g_houses[i].key, hub->key) == 0) return i;
    return -1;
}

// Game days until the region's hub can be moved; 0 when it can be now.
static float hub_days_left(const char *region) {
    Hub *hub = hub_of_region(region);
    if (!hub || cfg_test_mode) return 0.0f;
    float since = (game_clock() - hub->set_at) / 24.0f;
    if (since < 0.0f) return 0.0f; // the clock went backwards: an older save was loaded
    return since >= cfg_hub_cooldown_days ? 0.0f : cfg_hub_cooldown_days - since;
}

static void set_hub(const House *h) {
    Hub *hub = hub_of_region(hub_region(h));
    if (!hub) {
        if (g_hub_count >= MAX_HUBS) return;
        hub = &g_hubs[g_hub_count++];
        memset(hub, 0, sizeof *hub);
        snprintf(hub->region, STR, "%s", hub_region(h));
    } else {
        snprintf(hub->prev_key, STR, "%s", hub->key);
        hub->prev_set_at = hub->set_at;
    }
    snprintf(hub->key, STR, "%s", h->key);
    hub->set_at = game_clock();
    save_hubs();
    H->log("fast-travel: hub for %s set to %s at hour %.1f", hub->region, hub->key, hub->set_at);
}

// A hub set by mistake can be undone for a short while: the hub it replaced
// comes back, with the wait it already had.
static bool hub_can_undo(const House *h) {
    if (!is_hub(h)) return false;
    float since = game_clock() - hub_of_region(hub_region(h))->set_at;
    return since >= 0.0f && since <= cfg_hub_grace_hours;
}

static void undo_hub(const House *h) {
    Hub *hub = hub_of_region(hub_region(h));
    if (!hub) return;
    H->log("fast-travel: hub for %s undone (%s), back to %s", hub->region, hub->key, *hub->prev_key ? hub->prev_key : "none");
    if (*hub->prev_key) {
        snprintf(hub->key, STR, "%s", hub->prev_key);
        hub->set_at = hub->prev_set_at;
        hub->prev_key[0] = 0;
    } else {
        *hub = g_hubs[--g_hub_count];
    }
    save_hubs();
}

static bool trip_origin(House *out) {
    if (g_here >= 0 && (cfg_test_mode || (cfg_hubs ? is_hub(&g_houses[g_here]) : is_destination(&g_houses[g_here])))) { *out = g_houses[g_here]; return true; }
    if (!cfg_test_mode) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->name, STR, "here");
    void *args[] = {H->new_string(g_scene)};
    if (!call_bool(m_is_outdoors, NULL, args)) return true; // indoors, not recorded yet: no known position
    snprintf(out->outdoor, STR, "%s", g_scene);
    TldObject *t = H->invoke(m_get_player_transform, NULL, NULL, NULL);
    TldObject *pos = t ? H->invoke(m_get_position, t, NULL, NULL) : NULL;
    if (pos) out->door = *(TldVec3 *)H->unbox(pos);
    return true;
}

static bool can_travel_to(const House *from, int i) {
    const House *to = &g_houses[i];
    // Places read from the save file have no arrival point; the game is left
    // to use the interior's own default entrance for those.
    // Any other known place will do, in this region or another: a trip to
    // another region is charged by the regions crossed.
    // Under the real rules the place must be a safe house: one where a bed
    // was seen on a visit with the addon running. Places read from the save
    // file start unconfirmed, as the save does not say what is inside them.
    (void)from;
    if (i == g_here) return false;
    if (cfg_hubs) return cfg_test_mode || is_hub(to);
    // Somewhere to sleep at the far end is required: a bed or a bedroll.
    return cfg_test_mode || (is_destination(to) && place_discovered(to) && to->bed);
}

static void select_next(void) {
    House here;
    if (!trip_origin(&here)) { hud("Fast travel only works from inside a fast travel location"); return; }
    char gear[STR] = "nothing";
    cost_item(gear);
    for (int step = 1; step <= g_count; step++) {
        int i = ((g_selected < 0 ? (g_here < 0 ? -1 : g_here) : g_selected) + step) % g_count;
        if (!can_travel_to(&here, i)) continue;
        g_selected = i;
        TripPlan p = plan_trip(&here, &g_houses[i]);
        char msg[400];
        snprintf(msg, sizeof msg, "%s: %.0f m, %.1f h. Food %.0f of %.0f kcal%s. Water about %.1f L%s. Cost %d %s. %s to go",
                 g_houses[i].name, p.metres, p.hours, p.kcal_have, p.kcal_need, p.short_food ? " (NOT ENOUGH)" : "",
                 p.litres_need, p.short_water ? " (YOU WILL DEHYDRATE)" : "", cfg_count, gear_label(gear),
                 key_label(cfg_key_go));
        hud_now(msg);
        return;
    }
    hud(cfg_test_mode ? "No visited place to travel to yet" : "No other fast travel location visited yet");
}

// The game clock in hours since day 0.
static float game_clock(void) {
    TldObject *tod = H->invoke(m_get_time_of_day, NULL, NULL, NULL);
    if (!tod) return 0;
    TldObject *d = H->invoke(m_day_number, tod, NULL, NULL), *h = H->invoke(m_hour, tod, NULL, NULL),
              *m = H->invoke(m_minutes, tod, NULL, NULL);
    if (!d || !h || !m) return 0;
    return *(int32_t *)H->unbox(d) * 24.0f + *(int32_t *)H->unbox(h) + *(int32_t *)H->unbox(m) / 60.0f;
}

static TldObject *hud_panel(void) {
    if (!g_hud_type) return NULL;
    void *args[] = {g_hud_type};
    return H->invoke(m_find_object, NULL, args, NULL);
}

// Tells the player a trip is under way: the large location title, a line
// that stays on the HUD until cleared, and a timed HUD message.
// One plain HUD line, in the same style as the game's other messages, shown
// only for as long as the time takes to pass.
static void banner(const char *title, const char *subtitle, float seconds) {
    char line[420];
    snprintf(line, sizeof line, "%s. %s", title, subtitle);
    if (m_add_message_timed) {
        uint8_t high_priority = 1, ignore_overlay = 1;
        void *args[] = {H->new_string(line), &seconds, &high_priority, &ignore_overlay};
        H->invoke(m_add_message_timed, NULL, args, NULL);
    } else {
        hud(line);
    }
}

static void clear_banner(void) {
    TldObject *panel = hud_panel();
    if (panel && m_clear_warning) H->invoke(m_clear_warning, panel, NULL, NULL);
}

static float day_scale(TldObject *tod) {
    TldObject *r = H->invoke(m_get_day_scale, tod, NULL, NULL);
    return r ? *(float *)H->unbox(r) : 1.0f;
}

static bool time_lapse_active(void) {
    TldObject *tod = H->invoke(m_get_time_of_day, NULL, NULL, NULL);
    return tod && call_bool(m_time_lapse_active, tod, NULL);
}

// Go key: check the trip, then pass the travel time on the spot.
static bool pack_open(const TripPlan *plan, const char *gear);
static void start_trip(void);
static void depart(void);
static float g_credit_kcal, g_credit_water; // packed supplies: kcal covered, and share of the water need (0 to 1)

// The go key and the map picker come here: check the trip, then pack for it.
static bool player_position(TldVec3 *out) {
    TldObject *t = H->invoke(m_get_player_transform, NULL, NULL, NULL);
    TldObject *pos = t ? H->invoke(m_get_position, t, NULL, NULL) : NULL;
    if (!pos) return false;
    *out = *(TldVec3 *)H->unbox(pos);
    return true;
}

static bool scene_is_outdoors(void) {
    static char checked[STR];
    static bool outdoors;
    if (strcmp(checked, g_scene) != 0) {
        snprintf(checked, STR, "%s", g_scene);
        void *args[] = {H->new_string(g_scene)};
        outdoors = *g_scene && call_bool(m_is_outdoors, NULL, args);
    }
    return outdoors;
}

// Where the player is standing, for adding an outdoor place to the names file.
static void log_position(void) {
    TldVec3 p;
    if (!*g_scene || !scene_is_outdoors() || !player_position(&p)) return;
    H->log("fast-travel: outdoors in %s at:%.1f,%.1f,%.1f", g_scene, p.x, p.y, p.z);
}

// ------------------------------------------------------- fit to travel
//
// A trip stands in for a walk, so what would stop the walk stops the trip:
// carrying too much, being exhausted, an injury, or hauling something big.

static TldClass *g_gm_class;

// Asks one of the player's components a yes/no question, e.g.
// GameManager.GetFatigueComponent().IsExhausted(). False when it can't be asked.
static bool component_says(const char *getter, const char *question) {
    static struct { const char *getter, *question; TldMethod *get, *ask; bool tried; } cache[24];
    static int cached;
    int k = 0;
    while (k < cached && (cache[k].getter != getter || cache[k].question != question)) k++;
    if (k == cached) {
        if (cached >= 24) return false;
        cache[k].getter = getter;
        cache[k].question = question;
        cached++;
    }
    if (!g_gm_class || !object_get_class) return false;
    if (!cache[k].get) cache[k].get = H->find_method(g_gm_class, getter, 0);
    if (!cache[k].get) {
        if (!cache[k].tried) { cache[k].tried = true; H->log("fast-travel: rule check %s is not in this game version", getter); }
        return false;
    }
    TldObject *component = H->invoke(cache[k].get, NULL, NULL, NULL);
    if (!component) return false;
    if (!cache[k].ask) cache[k].ask = H->find_method(object_get_class(component), question, 0);
    if (!cache[k].ask) {
        if (!cache[k].tried) { cache[k].tried = true; H->log("fast-travel: rule check %s.%s is not in this game version", getter, question); }
        return false;
    }
    return call_bool(cache[k].ask, component, NULL);
}

// A game class found by name alone, whatever namespace it is in.
static void *class_named(const char *name) {
    void *(*domain_get)(void) = (void *(*)(void))H->il2cpp_symbol("il2cpp_domain_get");
    void **(*assemblies)(void *, size_t *) = (void **(*)(void *, size_t *))H->il2cpp_symbol("il2cpp_domain_get_assemblies");
    void *(*image_of)(void *) = (void *(*)(void *))H->il2cpp_symbol("il2cpp_assembly_get_image");
    size_t (*class_count)(void *) = (size_t (*)(void *))H->il2cpp_symbol("il2cpp_image_get_class_count");
    void *(*class_at)(void *, size_t) = (void *(*)(void *, size_t))H->il2cpp_symbol("il2cpp_image_get_class");
    const char *(*name_of)(void *) = (const char *(*)(void *))H->il2cpp_symbol("il2cpp_class_get_name");
    const char *(*image_name)(void *) = (const char *(*)(void *))H->il2cpp_symbol("il2cpp_image_get_name");
    if (!domain_get || !assemblies || !image_of || !class_count || !class_at || !name_of || !image_name) return NULL;
    size_t n = 0;
    void **list = assemblies(domain_get(), &n);
    for (size_t a = 0; a < n; a++) {
        void *image = image_of(list[a]);
        if (!image || strncmp(image_name(image), "Assembly-CSharp", 15) != 0) continue;
        size_t count = class_count(image);
        for (size_t c = 0; c < count; c++) {
            void *k = class_at(image, c);
            if (k && strcmp(name_of(k), name) == 0) return k;
        }
    }
    return NULL;
}

// True while the player is carrying a travois, a carcass or a body.
static bool carrying_big_item(void) {
    static TldMethod *instance, *carried;
    static bool tried;
    if (!tried) {
        tried = true;
        void *k = class_named("BigCarrySystem");
        if (k) { instance = H->find_method(k, "get_Instance", 0); carried = H->find_method(k, "get_CarriedItem", 0); }
        if (!instance || !carried) H->log("fast-travel: rule check for carried loads is not in this game version");
    }
    if (!instance || !carried) return false;
    TldObject *system = H->invoke(instance, NULL, NULL, NULL);
    return system && H->invoke(carried, system, NULL, NULL) != NULL;
}

// What stops a trip right now, as a sentence for the player; NULL if nothing.
static const char *travel_blocker(void) {
    static const struct { const char *getter, *question, *text; } INJURIES[] = {
        {"GetBloodLossComponent", "HasBloodLoss", "You are bleeding. Treat it before you travel."},
        {"GetSprainedAnkleComponent", "HasSprainedAnkle", "You have a sprained ankle. Treat it before you travel."},
        {"GetSprainedWristComponent", "HasSprainedWrist", "You have a sprained wrist. Treat it before you travel."},
        {"GetBrokenRibComponent", "HasBrokenRib", "You have broken ribs. You cannot travel until they heal."},
        {"GetBurnsComponent", "HasBurns", "You have burns. Treat them before you travel."},
        {"GetBurnsElectricComponent", "HasBurnsElectric", "You have burns. Treat them before you travel."},
        {"GetInfectionComponent", "HasUntreatedInfection", "You have an untreated infection. Treat it before you travel."},
    };
    static bool reported;
    if (!reported) {
        reported = true;
        bool hurt = false;
        for (size_t i = 0; i < sizeof INJURIES / sizeof INJURIES[0]; i++) hurt |= component_says(INJURIES[i].getter, INJURIES[i].question);
        H->log("fast-travel: travel rules checked: hauling %d, overburdened %d, exhausted %d, injured %d%s", carrying_big_item(),
               component_says("GetEncumberComponent", "IsEncumbered"), component_says("GetFatigueComponent", "IsExhausted"), hurt,
               cfg_test_mode ? " (test mode: not enforced)" : "");
    }
    if (cfg_test_mode) return NULL;
    if (cfg_rule_carrying && carrying_big_item()) return "You cannot travel while hauling a load. Put it down first.";
    if (cfg_rule_encumbered && component_says("GetEncumberComponent", "IsEncumbered")) return "You are carrying too much to travel. Drop some weight first.";
    if (cfg_rule_exhausted && component_says("GetFatigueComponent", "IsExhausted")) return "You are too exhausted to travel. Rest first.";
    if (cfg_rule_injured)
        for (size_t i = 0; i < sizeof INJURIES / sizeof INJURIES[0]; i++)
            if (component_says(INJURIES[i].getter, INJURIES[i].question)) return INJURIES[i].text;
    static const struct { const char *getter, *question, *text; } ILLNESSES[] = {
        {"GetFoodPoisoningComponent", "HasFoodPoisoning", "You have food poisoning. You cannot travel until it passes."},
        {"GetDysenteryComponent", "HasDysentery", "You have dysentery. You cannot travel until it passes."},
        {"GetHypothermiaComponent", "HasHypothermia", "You have hypothermia. You cannot travel until you recover."},
        {"GetIntestinalParasitesComponent", "HasIntestinalParasites", "You have intestinal parasites. You cannot travel until they are cured."},
        {"GetInfectionComponent", "HasInfection", "You have an infection. You cannot travel until it clears."},
    };
    if (cfg_rule_ill)
        for (size_t i = 0; i < sizeof ILLNESSES / sizeof ILLNESSES[0]; i++)
            if (component_says(ILLNESSES[i].getter, ILLNESSES[i].question)) return ILLNESSES[i].text;
    float wait = trip_wait_left();
    if (wait > 0.0f) {
        static char text[160];
        if (wait < 1.0f) snprintf(text, sizeof text, "You have already travelled today. You can travel again in %.0f minutes.", fmaxf(wait * 60.0f, 1.0f));
        else snprintf(text, sizeof text, "You have already travelled today. You can travel again in %.0f hour%s.", ceilf(wait), ceilf(wait) == 1.0f ? "" : "s");
        return text;
    }
    return NULL;
}

static void request_trip(void) {
    House here;
    if (!trip_origin(&here)) { hud("Fast travel only works from inside a fast travel location"); return; }
    if (g_selected < 0 || g_selected >= g_count || !can_travel_to(&here, g_selected)) {
        g_selected = -1;
        char pick[80];
        snprintf(pick, sizeof pick, "Press %s to pick a destination", key_label(cfg_key_next));
        hud_now(pick);
        return;
    }
    if (scene_loading() || time_lapse_active()) return;
    const char *blocked = travel_blocker();
    if (blocked) { hud_now(blocked); H->log("fast-travel: trip refused: %s", blocked); return; }
    char gear[STR] = "";
    cost_item(gear);
    TripPlan p = plan_trip(&here, &g_houses[g_selected]);
    // Test mode is free: no pack, no item, no food or water.
    if (cfg_test_mode || !pack_open(&p, gear)) start_trip();
}

static void start_trip(void) {
    House here;
    if (!trip_origin(&here)) { hud("Fast travel only works from inside a fast travel location"); return; }
    if (g_selected < 0 || g_selected >= g_count || !can_travel_to(&here, g_selected)) {
        g_selected = -1;
        char pick[80];
        snprintf(pick, sizeof pick, "Press %s to pick a destination", key_label(cfg_key_next));
        hud_now(pick);
        return;
    }
    if (scene_loading() || time_lapse_active()) return;
    const House *dest = &g_houses[g_selected];

    char gear[STR] = "";
    if (!cfg_test_mode && cfg_count > 0 && (!cost_item(gear) || items_held(gear) < cfg_count)) {
        char msg[200];
        snprintf(msg, sizeof msg, "Fast travel needs %d %s", cfg_count, *gear ? gear_label(gear) : "item");
        hud(msg);
        return;
    }

    TripPlan p = plan_trip(&here, dest);
    TldObject *tod = H->invoke(m_get_time_of_day, NULL, NULL, NULL);
    if (!tod) return;

    g_trip.phase = TRIP_PASSING_TIME;
    g_trip.dest = g_selected;
    g_trip.hours = p.hours;
    g_trip.start_clock = game_clock();
    g_trip.phase_started = now_seconds();
    g_trip.stable = 0;
    g_trip.saw_loading = false;
    snprintf(g_trip.gear, STR, "%s", gear);

    // Test mode: no time passes, straight to the destination.
    if (cfg_test_mode) {
        g_trip.hours = 0.0f;
        g_credit_kcal = g_credit_water = 0.0f;
        H->log("fast-travel: test mode trip from %s (%s) to %s, no time passed", here.name, g_scene, dest->name);
        depart();
        return;
    }

    // AccelerateTime runs for a fixed real duration and then restores normal
    // speed by itself. (TimeOfDay.Accelerate only starts the speed-up and
    // leaves stopping it to the caller, which is why earlier builds ran on.)
    g_trip.day_scale = day_scale(tod);
    float minutes = p.hours * 60.0f, real_seconds = fminf(fmaxf(p.hours * 2.0f, 3.0f), 8.0f);
    void *args[] = {&minutes, &real_seconds};
    bool threw = false;
    H->invoke(m_accelerate_time, tod, args, &threw);
    if (threw) { g_trip.phase = TRIP_NONE; hud("Fast travel failed, see host.log"); return; }

    char title[200], sub[200];
    snprintf(title, sizeof title, "Travelling to %s", place_label(dest));
    if (p.hours < 1.0f) snprintf(sub, sizeof sub, "About %.0f minutes", p.hours * 60.0f);
    else snprintf(sub, sizeof sub, "About %.1f hours", p.hours);
    banner(title, sub, real_seconds);
    H->log("fast-travel: travelling from %s (%s) to %s, %.0f m, %.2f h", here.name, g_scene, dest->name, p.metres,
           p.hours);
}

// The travel time has passed: pay, then load the destination the way a
// door would, saving the scene we leave under its own name.
static void depart(void) {
    const House *dest = &g_houses[g_trip.dest];
    TldObject *td = NULL;
    H->get_static(f_transition, &td);
    if (!td) {
        g_trip.phase = TRIP_NONE;
        hud("Fast travel failed, see host.log");
        H->log("fast-travel: no transition data");
        return;
    }

    // Passing time burns calories at the standing rate; add the difference
    // so the trip costs what walking it would have.
    TldObject *hunger = H->invoke(m_get_hunger, NULL, NULL, NULL);
    if (hunger && !cfg_test_mode) {
        float extra = g_trip.hours * (get_float(hunger, f_burn_walk) - get_float(hunger, f_burn_stand));
        // Packed food gives back what it covered.
        float left = fmaxf(get_float(hunger, f_calories) - fmaxf(extra, 0), 0) + g_credit_kcal;
        H->set_field(hunger, f_calories, &left);
    }
    TldObject *thirst = H->invoke(m_get_thirst, NULL, NULL, NULL);
    if (thirst && g_credit_water > 0.0f) {
        float gain = g_trip.hours / 24.0f * get_float(thirst, f_thirst_per_day);
        float now_thirst = fmaxf(get_float(thirst, f_thirst) - gain * g_credit_water, 0.0f);
        H->set_field(thirst, f_thirst, &now_thirst);
    }
    if (g_credit_kcal > 0.0f || g_credit_water > 0.0f)
        H->log("fast-travel: packed supplies gave back %.0f kcal and %.0f%% of the thirst", g_credit_kcal, g_credit_water * 100.0f);
    g_credit_kcal = g_credit_water = 0.0f;

    if (!cfg_test_mode && cfg_count > 0 && *g_trip.gear) {
        TldObject *inv = H->invoke(m_get_inventory, NULL, NULL, NULL);
        int32_t count = cfg_count;
        uint8_t ignore_worn_out = 0;
        void *rm_args[] = {H->new_string(g_trip.gear), &count, &ignore_worn_out};
        H->invoke(m_remove_gear, inv, rm_args, NULL);
        H->log("fast-travel: paid %d %s", cfg_count, g_trip.gear);
    }

    // Mirror LoadScene.PerformSceneLoad, the game's own door code: fill in
    // where we are going, then call GameManager.LoadScene with the save name
    // of the scene we are in. That call saves the game (as walking through a
    // door does) before loading, and the destination is then restored from
    // its own saved contents.
    TldObject *leaving = NULL;
    H->get_field(td, f_td_current, &leaving);
    if (!leaving) H->get_field(td, f_td_next, &leaving);
    if (!leaving) leaving = H->new_string(g_scene);
    char leaving_name[STR];
    copy_str(leaving_name, leaving);
    uint8_t no_teleport = 0;
    TldVec3 door = dest->door;
    set_str_field(td, f_td_next, is_outdoor_place(dest) ? dest->scene : dest->key);
    set_str_field(td, f_td_spawn, dest->spawn);
    set_str_field(td, f_td_trigger, dest->trigger);
    set_str_field(td, f_td_location, dest->location);
    set_str_field(td, f_td_loc_id, dest->loc_id);
    set_str_field(td, f_td_outdoor, dest->outdoor);
    H->set_field(td, f_td_pos, &door);
    H->set_field(td, f_td_teleport, &no_teleport);

    bool threw = false;
    void *ls_args[] = {H->new_string(dest->scene), leaving};
    H->invoke(m_load_scene, NULL, ls_args, &threw);
    if (threw) { g_trip.phase = TRIP_NONE; hud("Fast travel failed, see host.log"); return; }
    H->log("fast-travel: saved %s, restoring %s", leaving_name, dest->key);
    if (!cfg_test_mode) save_last_trip(game_clock());

    g_trip.phase = TRIP_LOADING;
    g_trip.phase_started = now_seconds();
    g_trip.stable = 0;
    g_trip.saw_loading = false;
    H->log("fast-travel: loading %s (spawn %s)", dest->scene, dest->spawn);
}

// Runs every POLL_SECONDS while a trip is under way.
static void trip_update(void) {
    double waited = now_seconds() - g_trip.phase_started;

    if (g_trip.phase == TRIP_PASSING_TIME) {
        if (waited < 1.0) return; // give the time lapse a moment to start
        float passed = game_clock() - g_trip.start_clock;
        bool enough = passed >= g_trip.hours - 0.02f;
        if (!enough && time_lapse_active() && waited < 20.0) return;

        // Make sure the clock is back at normal speed, whatever happened.
        TldObject *tod = H->invoke(m_get_time_of_day, NULL, NULL, NULL);
        if (tod && fabsf(day_scale(tod) - g_trip.day_scale) > 0.0001f) {
            float scale = g_trip.day_scale;
            void *scale_args[] = {&scale};
            H->invoke(m_set_day_scale, tod, scale_args, NULL);
        }
        clear_banner();
        TldObject *pm = H->invoke(m_get_player_manager, NULL, NULL, NULL);
        if (!pm || call_bool(m_player_dead, pm, NULL)) {
            g_trip.phase = TRIP_NONE;
            H->log("fast-travel: the player died on the way");
            return;
        }
        // Cancelling the time lapse cancels the trip.
        if (passed < g_trip.hours * 0.5f) {
            g_trip.phase = TRIP_NONE;
            hud("Trip cancelled");
            H->log("fast-travel: cancelled, only %.2f of %.2f h passed", passed, g_trip.hours);
            return;
        }
        H->log("fast-travel: %.2f h passed", passed);
        depart();
        return;
    }

    // TRIP_LOADING: the active scene name flips as soon as the load starts,
    // so wait to see the loading screen come and go.
    if (waited > 180.0) {
        g_trip.phase = TRIP_NONE;
        H->log("fast-travel: gave up waiting for the destination to load");
        return;
    }
    if (scene_loading()) { g_trip.saw_loading = true; g_trip.stable = 0; return; }
    if (!g_trip.saw_loading && waited < 20.0) return;
    char scene[STR];
    static_str(f_active_scene, scene);
    if (!in_game() || strcmp(scene, g_houses[g_trip.dest].scene) != 0) { g_trip.stable = 0; return; }
    if (is_outdoor_place(&g_houses[g_trip.dest]) && g_trip.stable == 0) {
        // No door to arrive through: put the player on the place's point.
        static TldMethod *teleport;
        TldObject *pm = H->invoke(m_get_player_manager, NULL, NULL, NULL);
        if (pm && !teleport) teleport = H->find_method(object_get_class(pm), "TeleportPlayer", 2);
        TldVec3 point = g_houses[g_trip.dest].door;
        float facing[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        void *args[] = {&point, facing};
        bool threw = false;
        if (pm && teleport) H->invoke(teleport, pm, args, &threw);
        H->log("fast-travel: placed at %.1f, %.1f, %.1f%s", point.x, point.y, point.z, !pm || !teleport || threw ? " (FAILED)" : "");
    }
    if (++g_trip.stable < 4) return;
    g_trip.phase = TRIP_NONE;
    // The scene was not followed during the trip. Forget the place we left,
    // or its bed check would run against this scene.
    g_here = -1;
    g_scene_done = false;
    g_scene[0] = 0;
    snprintf(g_arrived_key, STR, "%s", g_houses[g_trip.dest].key);
    char msg[256];
    if (g_trip.hours <= 0.0f) snprintf(msg, sizeof msg, "Arrived at %s", place_label(&g_houses[g_trip.dest]));
    else snprintf(msg, sizeof msg, "Arrived at %s after %.1f hours", place_label(&g_houses[g_trip.dest]), g_trip.hours);
    hud(msg);
    H->log("fast-travel: arrived at %s after %.0f s%s", g_houses[g_trip.dest].name, waited,
           g_trip.saw_loading ? "" : " (never saw the loading screen)");
}

// ------------------------------------------------------------------ entry

// ------------------------------------------------------------ menu and map
//
// The space bar menu's Navigation ring gets a second "map" entry labelled
// Fast travel. It carries the map entry's own action, so choosing it opens
// the game's map; the addon then treats that map as a destination picker:
// point at a visited place and press the go key (or Enter).

enum { KEY_RETURN = 13 };
static bool g_menu_ok;
static TldObject *g_radial_type, *g_map_type;
static TldField *f_rad_arms, *f_rad_map_info, *f_arm_info, *f_arm_callback, *f_arm_hovered, *f_arm_hover_name;
static TldField *f_arm_center, *f_map_hover_icon, *f_map_header, *f_icon_loc_id;
static TldMethod *m_rad_enabled, *m_rad_add, *m_arm_is_empty, *m_map_enabled, *m_map_cancel, *m_label_set_text;
static TldObject *g_radial, *g_map;
static void *g_map_last_icon;
static double g_last_find, g_ours_hovered_at = -100.0, g_last_add_try, g_go_at;
static bool g_map_mode, g_map_was_open, g_add_logged;
// The game's own "open the Journal" menu action. Our entry uses it when the
// Journal is the picker, so the map never opens.
static TldMethod *m_rad_delegate;
static int g_radial_journal = -1;
static bool g_entry_opens_journal;
static bool journal_wanted(void);
static int g_map_match = -1;
// A second entry, shown only inside a place that can become the hub (or, for
// a short while after, be undone as one). Choosing it does that at once and
// opens the page to show the result.
static double g_hub_hovered_at = -100.0, g_last_hub_add_try;
static bool g_hub_menu_pending;

static TldObject *find_panel(TldObject *type) {
    void *args[] = {type};
    return H->invoke(m_find_object, NULL, args, NULL);
}

static void map_header(const char *text) {
    TldObject *label = NULL;
    H->get_field(g_map, f_map_header, &label);
    if (!label) return;
    void *args[] = {H->new_string(text)};
    H->invoke(m_label_set_text, label, args, NULL);
}

static TldObject *g_hub_info; // unused: the hub entry is told apart by its name

static bool arm_is_hub_entry(TldObject *a) {
    char name[STR] = "";
    get_str_field(a, f_arm_hover_name, name);
    return strcmp(name, "Set hub here") == 0 || strcmp(name, "Undo hub") == 0;
}

// The hub entry uses the map entry's icon, like Fast travel, and is told
// apart by its name. hub_arm is the one already in the ring, if any.
static void radial_hub_entry(TldObject **arm, size_t n, double now, TldObject *map_info, TldObject *map_arm, TldObject *fast_arm,
                             TldObject *hub_arm) {
    if (!cfg_hubs || cfg_test_mode || !m_rad_delegate || g_radial_journal < 0) return;
    if (hub_arm) {
        uint8_t hovered = 0;
        H->get_field(hub_arm, f_arm_hovered, &hovered);
        if (hovered) g_hub_hovered_at = now;
        return;
    }
    if (g_here < 0 || g_here >= g_count || now - g_last_hub_add_try < 0.5) return;
    TldObject *icon = map_info;
    const House *at = &g_houses[g_here];
    bool undo = is_hub(at) && hub_can_undo(at);
    if (is_hub(at) && !undo) return;
    g_last_hub_add_try = now;
    int32_t type = g_radial_journal;
    void *type_args[] = {&type};
    bool threw = false;
    TldObject *callback = H->invoke(m_rad_delegate, g_radial, type_args, &threw);
    if (threw || !callback) return;
    uint8_t no = 0;
    void *args[] = {icon, callback, &no, &no};
    H->invoke(m_rad_add, g_radial, args, &threw);
    TldObject *added = NULL;
    for (size_t i = 0; i < n && i < 32; i++) {
        TldObject *info = NULL;
        if (!arm[i] || arm[i] == map_arm || arm[i] == fast_arm) continue;
        H->get_field(arm[i], f_arm_info, &info);
        if (info == icon && !call_bool(m_arm_is_empty, arm[i], NULL)) added = arm[i];
    }
    // The entry is added as a second map entry, which is known to work, and
    // then shown with an item's picture, the way the menu shows gear.
    bool drawn = false;
    if (added) {
        static TldMethod *override_icon;
        if (!override_icon)
            override_icon = H->find_method_sig(object_get_class(added), "OverrideSpriteWithGearIcon", "System.String,System.Boolean,System.String");
        const char *label = undo ? "Undo hub" : "Set hub here";
        if (override_icon) {
            bool icon_threw = false;
            void *icon_args[] = {H->new_string(cfg_hub_icon), &no, H->new_string(label)};
            H->invoke(override_icon, added, icon_args, &icon_threw);
            drawn = !icon_threw;
        }
        H->set_field(added, f_arm_hover_name, H->new_string(label));
    }
    static int logged = -1;
    if (logged != (added != NULL)) {
        logged = added != NULL;
        H->log("fast-travel: hub menu entry %s%s", added ? "added to the Navigation ring" : threw ? "failed (exception)" : "failed (no free slot)",
               !added ? "" : drawn ? ", with its own icon" : ", with the map's icon");
    }
}

static void radial_update(double now) {
    TldObject *arms = NULL, *map_info = NULL;
    H->get_field(g_radial, f_rad_arms, &arms);
    H->get_field(g_radial, f_rad_map_info, &map_info);
    if (!arms || !map_info) return;
    size_t n = *(uintptr_t *)((char *)arms + 0x18);
    TldObject **arm = (TldObject **)((char *)arms + 0x20);
    for (int pass = 0; pass < 2; pass++) {
        TldObject *map_arm = NULL, *ours = NULL, *hub_arm = NULL;
        for (size_t i = 0; i < n && i < 32; i++) {
            if (!arm[i]) continue;
            TldObject *info = NULL;
            uint8_t center = 0;
            H->get_field(arm[i], f_arm_info, &info);
            H->get_field(arm[i], f_arm_center, &center);
            if (center || call_bool(m_arm_is_empty, arm[i], NULL)) continue;
            if (g_hub_info && info == g_hub_info) { hub_arm = arm[i]; continue; }
            if (info != map_info) continue;
            if (!map_arm) map_arm = arm[i];
            else if (arm_is_hub_entry(arm[i])) hub_arm = arm[i];
            else ours = arm[i];
        }
        if (!map_arm) return; // not the Navigation ring
        if (ours) {
            uint8_t hovered = 0;
            H->get_field(ours, f_arm_hovered, &hovered);
            if (hovered) g_ours_hovered_at = now;
            radial_hub_entry(arm, n, now, map_info, map_arm, ours, hub_arm);
            return;
        }
        if (pass == 1 || now - g_last_add_try < 0.5) return;
        g_last_add_try = now;
        TldObject *callback = NULL;
        g_entry_opens_journal = false;
        if (journal_wanted() && m_rad_delegate && g_radial_journal >= 0) {
            int32_t type = g_radial_journal;
            void *type_args[] = {&type};
            bool delegate_threw = false;
            callback = H->invoke(m_rad_delegate, g_radial, type_args, &delegate_threw);
            if (delegate_threw) callback = NULL;
            g_entry_opens_journal = callback != NULL;
        }
        if (!callback) H->get_field(map_arm, f_arm_callback, &callback);
        if (!callback) return;
        uint8_t no = 0;
        bool threw = false;
        void *args[] = {map_info, callback, &no, &no};
        H->invoke(m_rad_add, g_radial, args, &threw);
        // Name the newest matching entry.
        TldObject *added = NULL;
        for (size_t i = 0; i < n && i < 32; i++) {
            TldObject *info = NULL;
            if (!arm[i] || arm[i] == map_arm) continue;
            H->get_field(arm[i], f_arm_info, &info);
            if (info == map_info && !call_bool(m_arm_is_empty, arm[i], NULL)) added = arm[i];
        }
        if (added) H->set_field(added, f_arm_hover_name, H->new_string("Fast travel"));
        if (!g_add_logged) {
            g_add_logged = true;
            H->log("fast-travel: menu entry opens %s", g_entry_opens_journal ? "the journal directly" : "the map first");
            H->log("fast-travel: menu entry %s", added ? "added to the Navigation ring" : threw ? "failed (exception)" : "failed (no free slot)");
        }
    }
}

static TldMethod *m_map_world_to_map, *m_map_name_of_scene, *m_get_local_position;

// How far a place's door is from a map icon, in map units; negative when it
// can't be worked out. Used to tell same-named buildings apart.
static float map_distance(TldObject *icon, const House *h) {
    if (!m_map_world_to_map || !m_map_name_of_scene || !m_get_local_position || !*h->outdoor) return -1.0f;
    TldObject *t = H->invoke(m_get_transform, icon, NULL, NULL);
    TldObject *local = t ? H->invoke(m_get_local_position, t, NULL, NULL) : NULL;
    void *name_args[] = {H->new_string(h->outdoor)};
    TldObject *region = H->invoke(m_map_name_of_scene, g_map, name_args, NULL);
    if (!local || !region) return -1.0f;
    TldVec3 door = h->door;
    void *args[] = {region, &door};
    TldObject *mapped = H->invoke(m_map_world_to_map, g_map, args, NULL);
    if (!mapped) return -1.0f;
    TldVec3 a = *(TldVec3 *)H->unbox(local), b = *(TldVec3 *)H->unbox(mapped);
    return sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y));
}

static void map_show_trip(const House *here) {
    char msg[400], gear[STR] = "nothing";
    cost_item(gear);
    TripPlan p = plan_trip(here, &g_houses[g_map_match]);
    snprintf(msg, sizeof msg, "FAST TRAVEL to %s: %.1f h. Food %.0f of %.0f kcal%s. Water %.1f L%s. Cost %d %s. Press %s or Enter",
             g_houses[g_map_match].name, p.hours, p.kcal_have, p.kcal_need, p.short_food ? " (NOT ENOUGH)" : "",
             p.litres_need, p.short_water ? " (YOU WILL DEHYDRATE)" : "", cfg_count, gear_label(gear),
             key_label(cfg_key_go));
    map_header(msg);
}

static void map_update(void) {
    // The next key steps through every reachable place, icon or not.
    if (H->key_down(cfg_key_next)) {
        House here;
        bool found = false;
        if (trip_origin(&here)) {
            for (int step = 1; step <= g_count && !found; step++) {
                int i = ((g_map_match < 0 ? -1 : g_map_match) + step) % g_count;
                if (!can_travel_to(&here, i)) continue;
                g_map_match = i;
                found = true;
            }
        }
        if (found) map_show_trip(&here);
        else map_header(cfg_test_mode ? "FAST TRAVEL: no visited place to travel to from here"
                                      : "FAST TRAVEL: no other fast travel location visited yet");
        H->log("fast-travel: map picker stepped to %s", found ? g_houses[g_map_match].key : "nothing");
    }
    TldObject *icon = NULL;
    H->get_field(g_map, f_map_hover_icon, &icon);
    if ((void *)icon != g_map_last_icon) {
        g_map_last_icon = icon;
        g_map_match = -1;
        if (!icon) {
            char tip[160];
            snprintf(tip, sizeof tip, "FAST TRAVEL: point at a place you have visited, or press %s to step through them", key_label(cfg_key_next));
            map_header(tip);
        } else {
            char id[STR] = "", text[STR] = "";
            get_str_field(icon, f_icon_loc_id, id);
            if (*id && m_localize) {
                void *args[] = {H->new_string(id)};
                copy_str(text, H->invoke(m_localize, NULL, args, NULL));
            }
            House here;
            bool origin = trip_origin(&here);
            int known = -1, candidates = 0;
            float best = -1.0f;
            for (int i = 0; i < g_count; i++) {
                const House *h = &g_houses[i];
                bool same = (*text && strcasecmp(text, h->name) == 0) || (*id && (strcmp(id, h->loc_id) == 0 || strcmp(id, h->location) == 0));
                // A building placed from this very icon (its ground height is
                // unknown, so 0) may be named differently from the icon.
                if (!same && h->door.y == 0.0f) {
                    float near = map_distance(icon, h);
                    same = near >= 0.0f && near < 2.0f;
                }
                if (!same) continue;
                known = i;
                if (!origin || !can_travel_to(&here, i)) continue;
                float d = map_distance(icon, h);
                if (g_map_match < 0 || (d >= 0.0f && (best < 0.0f || d < best))) { g_map_match = i; best = d; }
                candidates++;
            }
            // Same name but nowhere near this icon: a building in another region.
            if (g_map_match >= 0 && best > 10.0f) { known = g_map_match; g_map_match = -1; }
            char msg[400] = "";
            if (g_map_match >= 0) {
                map_show_trip(&here);
            } else if (known >= 0 && known != g_here && !g_houses[known].bed && !cfg_test_mode) {
                snprintf(msg, sizeof msg, "FAST TRAVEL: no bed confirmed at %s yet. Walk in once to add it", g_houses[known].name);
            } else if (known >= 0) {
                snprintf(msg, sizeof msg, "FAST TRAVEL: this %s is not one you have visited, or you are in it", g_houses[known].name);
            } else {
                snprintf(msg, sizeof msg, "FAST TRAVEL: %s is not a place you can travel to", *text ? text : "this");
            }
            if (*msg) map_header(msg);
            H->log("fast-travel: map icon id=%s text=%s -> %s (%d candidate(s), nearest %.1f map units)", id, text,
                   g_map_match >= 0 ? g_houses[g_map_match].key : known >= 0 ? "known, not reachable" : "no match",
                   candidates, best);
        }
    }
    if (g_map_match >= 0 && (H->key_down(cfg_key_go) || H->key_down(KEY_RETURN))) {
        g_selected = g_map_match;
        g_map_mode = false;
        H->invoke(m_map_cancel, g_map, NULL, NULL);
        g_go_at = now_seconds() + 0.4; // let the map close first
    }
}

// ------------------------------------------------------------ journal page
//
// The destination picker is the Journal's Cartography page, borrowed while it
// is opened from the Fast travel menu entry: regions on one side, and for the
// chosen region its safe houses, by name once discovered and "???" until
// then. A place is discovered by walking into it and finding a bed. The page
// is the game's own when the Journal is opened any other way.
//
// The undiscovered rows come from a fixed catalogue of places
// (fast-travel-catalog.tsv) and from places the save says were visited.

#define MAX_CATALOG 512
#define MAX_PAGE_REGIONS 40
#define MAX_PAGE_ROWS 96
// The curated list (fast-travel-places.tsv): the few places in each region
// that fast travel serves. Each line is the region's outdoor scene, how the
// place is recognised, and the name to show. A place is recognised by its
// scene or save name, or by "name:" and the name the game gives it.
typedef struct { char outdoor[STR], match[STR], label[STR]; } CatalogPlace;
static CatalogPlace g_catalog[MAX_CATALOG];
static int g_catalog_count;
static char g_nobed[MAX_CATALOG][STR];
static int g_nobed_count;
static bool g_lists_loaded;

static bool g_journal_ok, g_journal_mode;
static int g_state_cartography = 13;
static TldObject *g_log_type, *g_log;
static void *g_sai_class, *g_sai_list_class;
static TldMethod *m_log_enable_radial, *m_log_is_enabled, *m_log_enable, *m_log_refresh_rows, *m_row_set_region;
static TldMethod *m_sai_ctor, *m_sai_list_add, *m_sai_list_clear, *m_row_clear;
static TldField *f_log_regions, *f_log_region_rows, *f_log_region_index, *f_log_place_index, *f_log_region_offset;
static TldField *f_log_place_offset, *f_log_survey_state, *f_log_state, *f_log_header;
static TldField *f_sri_scene, *f_sri_count, *f_sri_percent, *f_sri_unlocked, *f_sri_places, *f_sai_name, *f_sai_done;
static int g_page_house[MAX_PAGE_REGIONS][MAX_PAGE_ROWS]; // house index for a row, -1 for "???"
static int g_page_rows[MAX_PAGE_REGIONS];
static void *g_page_marker;
static double g_journal_open_at, g_journal_opened_at;
static bool g_page_turned;
static int g_page_from = -1;
static TldMethod *m_log_cartography_button;

static bool known_no_bed(const char *key) {
    for (int i = 0; i < g_nobed_count; i++)
        if (strcmp(g_nobed[i], key) == 0) return true;
    return false;
}

static void load_place_lists(void) {
    if (g_lists_loaded) return;
    g_lists_loaded = true;
    char path[1400], line[600];
    snprintf(path, sizeof path, "%s/addons/fast-travel-places.tsv", H->host_dir());
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f) && g_catalog_count < MAX_CATALOG) {
            CatalogPlace *c = &g_catalog[g_catalog_count];
            if (line[0] != '#' && sscanf(line, "%127[^\t\r\n]\t%127[^\t\r\n]\t%127[^\t\r\n]", c->outdoor, c->match, c->label) == 3)
                g_catalog_count++;
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/addons/fast-travel-nobed.txt", H->host_dir());
    f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f) && g_nobed_count < MAX_CATALOG)
            if (sscanf(line, "%127[^\t\r\n]", g_nobed[g_nobed_count]) == 1) g_nobed_count++;
        fclose(f);
    }
    H->log("fast-travel: curated list of %d place(s), %d place(s) known to have no bed", g_catalog_count, g_nobed_count);
}

// A place with no bed is remembered for every save, so it stops being listed.
static void remember_no_bed(const char *key) {
    load_place_lists();
    if (!*key || known_no_bed(key) || g_nobed_count >= MAX_CATALOG) return;
    snprintf(g_nobed[g_nobed_count++], STR, "%s", key);
    char path[1400];
    snprintf(path, sizeof path, "%s/addons/fast-travel-nobed.txt", H->host_dir());
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%s\n", key); fclose(f); }
}

static int curated_index(const House *h);

// A place is discovered once the player has been inside it, and that is the
// only test: every place the addon knows is one the player has entered,
// either with the addon running or, by the save file's record, before it.
// Beds do not come into it.
static bool place_discovered(const House *h) {
    (void)h;
    return true;
}

// ------------------------------------------------------ outdoor places
//
// A few bases have no door and no loading screen: the Mountaineer's Hut is
// part of Timberwolf Mountain itself. The names file gives such a place as a
// point, "at:x,y,z" or "at:x,y,z,radius". Standing within the radius counts
// as being inside it, and a trip arrives at the point.

static bool is_outdoor_place(const House *h) { return strncmp(h->key, "at:", 3) == 0; }

static bool catalog_point(const CatalogPlace *c, TldVec3 *point, float *radius) {
    float x, y, z, r = 8.0f;
    if (sscanf(c->match, "at:%f,%f,%f,%f", &x, &y, &z, &r) < 3) return false;
    point->x = x; point->y = y; point->z = z;
    *radius = r;
    return true;
}

static void outdoor_key(const CatalogPlace *c, char *key) { snprintf(key, STR, "at:%.40s:%.70s", c->outdoor, c->label); }

static bool catalog_matches(const CatalogPlace *c, const House *h) {
    if (strcmp(c->outdoor, h->outdoor) != 0) return false;
    if (strncmp(c->match, "at:", 3) == 0) {
        char key[STR];
        outdoor_key(c, key);
        return strcmp(key, h->key) == 0;
    }
    if (strncmp(c->match, "name:", 5) == 0) return strcasecmp(c->match + 5, h->name) == 0;
    return strcmp(c->match, h->key) == 0 || strcmp(c->match, h->scene) == 0;
}

// Outdoors, standing at one of the names file's points is being in that place.
static void outdoor_watch(void) {
    if (!in_game() || scene_loading() || !*g_scene || !scene_is_outdoors()) return;
    TldVec3 p;
    if (!player_position(&p)) return;
    load_place_lists();
    int at = -1;
    for (int c = 0; c < g_catalog_count && at < 0; c++) {
        TldVec3 point;
        float radius;
        if (strcmp(g_catalog[c].outdoor, g_scene) != 0 || !catalog_point(&g_catalog[c], &point, &radius)) continue;
        if (distance(p, point) > radius || fabsf(p.y - point.y) > 4.0f) continue;
        char key[STR];
        outdoor_key(&g_catalog[c], key);
        for (int i = 0; i < g_count && at < 0; i++)
            if (strcmp(g_houses[i].key, key) == 0) at = i;
        if (at >= 0) {
            g_houses[at].door = point; // the file may have been corrected
        } else if (g_count < MAX_HOUSES) {
            House h = {0};
            snprintf(h.key, STR, "%s", key);
            snprintf(h.scene, STR, "%s", g_scene);
            snprintf(h.outdoor, STR, "%s", g_scene);
            snprintf(h.name, STR, "%s", g_catalog[c].label);
            h.door = point;
            h.bed = 1;
            g_houses[g_count] = h;
            at = g_count++;
            save_houses();
            H->log("fast-travel: entered %s (outdoors, in %s)", h.name, g_scene);
        }
    }
    if (at >= 0) g_here = at;
    else if (g_here >= 0 && is_outdoor_place(&g_houses[g_here])) g_here = -1;
}


static const char *curated_region_of_scene(const char *scene) {
    load_place_lists();
    for (int c = 0; c < g_catalog_count; c++)
        if (strcmp(g_catalog[c].match, scene) == 0) return g_catalog[c].outdoor;
    // Interiors whose door has no map icon, so the save can't place them.
    static const char *const KNOWN[][2] = {
        {"WhalingShipA", "WhalingStationRegion"},  {"WhalingMine", "WhalingStationRegion"},
        {"CanneryTrailerA", "CanneryRegion"},      {"MaintenanceShedB", "CanneryRegion"},
        {"RuralStoreA", "RuralRegion"},            {"BarnHouseA", "RuralRegion"},
        {"FarmHouseABasement", "RuralRegion"},     {"HouseBasementPV", "RuralRegion"},
        {"AshMine", "AshCanyonRegion"},            {"CanyonRoadCave", "CanyonRoadTransitionZone"},
    };
    for (size_t i = 0; i < sizeof KNOWN / sizeof KNOWN[0]; i++)
        if (strcmp(KNOWN[i][0], scene) == 0) return KNOWN[i][1];
    return NULL;
}

// Gives a region to places recorded without one, where it is known.
static void place_unplaced(void) {
    int placed = 0;
    for (int i = 0; i < g_count; i++) {
        if (*g_houses[i].outdoor) continue;
        const char *region = curated_region_of_scene(g_houses[i].scene);
        if (!region) continue;
        snprintf(g_houses[i].outdoor, STR, "%s", region);
        H->log("fast-travel: %s (%s) placed in %s", g_houses[i].name, g_houses[i].scene, region);
        placed++;
    }
    if (placed) save_houses();
}

// The place's line in the curated list, or -1. With no list, or
// curated_only=0, every safe house counts.
static int curated_index(const House *h) {
    load_place_lists();
    for (int c = 0; c < g_catalog_count; c++)
        if (catalog_matches(&g_catalog[c], h)) return c;
    return -1;
}

static bool is_destination(const House *h) {
    load_place_lists();
    return !cfg_curated_only || g_catalog_count == 0 || curated_index(h) >= 0;
}

// What a place is called on the page: its name in the list of known bases
// when it is there, as many interiors only have a generic name ("Cabin").
static const char *place_label(const House *h) {
    int c = curated_index(h);
    if (c >= 0) return g_catalog[c].label;
    // Whether a prepper cache is stocked or abandoned differs from game to
    // game, so the name doesn't say. Pleasant Valley's keep the game's name.
    if (strncmp(h->scene, "PrepperCache", 12) == 0 && strcmp(h->outdoor, "RuralRegion") != 0) return "Prepper Cache";
    return h->name;
}

static TldMethod *m_log_update_page;
static void page_fill(void);

static void *new_object(void *klass) {
    void *(*object_new)(void *) = (void *(*)(void *))H->il2cpp_symbol("il2cpp_object_new");
    return object_new(klass);
}

static void page_add_row(TldObject *places, const char *name, bool done) {
    TldObject *row = new_object(g_sai_class);
    H->invoke(m_sai_ctor, row, NULL, NULL);
    set_str_field(row, f_sai_name, name);
    uint8_t flag = done;
    H->set_field(row, f_sai_done, &flag);
    void *args[] = {row};
    H->invoke(m_sai_list_add, places, args, NULL);
}

// Replaces the page's rows with safe houses. The game rebuilds its own rows
// whenever the page is entered, so this runs again each time that happens.
static void *g_sri_class, *g_sri_list_class;
static TldMethod *m_sri_ctor, *m_sri_list_add, *m_sai_list_ctor;
static TldField *f_sri_name;

// Regions the game's own page leaves out. Each gets a row once the player
// has been inside a place there.
static const struct { const char *scene, *name; } EXTRA_REGIONS[] = {
    {"BlackrockRegion", "Blackrock"},
    {"AirfieldRegion", "Forsaken Airfield"},
    {"MiningRegion", "Zone of Contamination"},
    {"MountainPassRegion", "Sundered Pass"},
};

static TldField *f_log_region_scrollbar, *f_bar_steps, *f_log_region_rows_early;
static TldMethod *m_go_set_active, *m_go_components_early;
static TldObject *g_bar_type;

// The game sizes the region list's scrollbar for its own rows when it builds
// the page: one step for each row that does not fit. Rows added afterwards
// need the same sum done again, or they can't be scrolled to.
static void page_fix_scrollbar(TldObject *regions) {
    if (!f_log_region_scrollbar || !f_bar_steps || !f_log_region_rows_early || !m_go_set_active || !m_go_components_early || !g_bar_type) {
        H->log("fast-travel: the region list's scrollbar cannot be resized");
        return;
    }
    TldObject *bar = NULL, *rows = NULL;
    H->get_field(g_log, f_log_region_scrollbar, &bar);
    H->get_field(g_log, f_log_region_rows_early, &rows);
    void **unused = NULL;
    int n = list_items(regions, &unused), visible = list_items(rows, &unused), steps = n - visible + 1;
    if (!bar || steps <= 1) return;
    uint8_t on = 1;
    void *active_args[] = {&on};
    H->invoke(m_go_set_active, bar, active_args, NULL);
    void *args[] = {g_bar_type, &on};
    TldObject *found = H->invoke(m_go_components_early, bar, args, NULL);
    size_t count = found ? *(uintptr_t *)((char *)found + 0x18) : 0;
    TldObject **item = (TldObject **)((char *)found + 0x20);
    if (count && item[0]) { int32_t value = steps; H->set_field(item[0], f_bar_steps, &value); }
    static int logged_steps;
    if (logged_steps != steps) {
        logged_steps = steps;
        H->log("fast-travel: region list has %d row(s), %d fit, scrollbar %s to %d step(s)", n, visible, count ? "set" : "not found, could not be set", steps);
    }
}

// The scene name of the row that, in test mode, holds every visited place the
// other rows have no room for.
#define OTHER_ROW "FastTravelOtherPlaces"

// True when the page has a region row for this place.
static bool page_has_row_for(TldObject *regions, const House *h) {
    void **region = NULL;
    int n = list_items(regions, &region);
    for (int r = 0; r < n; r++) {
        char scene[STR] = "";
        if (region[r]) get_str_field(region[r], f_sri_scene, scene);
        if (strcmp(scene, OTHER_ROW) != 0 && strcmp(scene, hub_region(h)) == 0) return true;
    }
    return false;
}

static int page_add_regions(TldObject *regions) {
    int added = 0;
    if ((!cfg_hubs && !cfg_test_mode) || !g_sri_class || !m_sri_ctor || !m_sri_list_add || !f_sri_name) return 0;
    enum { EXTRAS = sizeof EXTRA_REGIONS / sizeof EXTRA_REGIONS[0] };
    for (size_t e = 0; e < EXTRAS + 1; e++) {
        const char *row_scene = e < EXTRAS ? EXTRA_REGIONS[e].scene : OTHER_ROW;
        const char *row_name = e < EXTRAS ? EXTRA_REGIONS[e].name : "Other Places";
        void **region = NULL;
        int n = list_items(regions, &region);
        bool present = false, visited = false;
        for (int r = 0; r < n && !present; r++) {
            char scene[STR] = "";
            if (region[r]) get_str_field(region[r], f_sri_scene, scene);
            present = strcmp(scene, row_scene) == 0;
        }
        if (e < EXTRAS) {
            for (int i = 0; i < g_count && !visited; i++) visited = strcmp(hub_region(&g_houses[i]), row_scene) == 0;
        } else if (cfg_test_mode) {
            // Last, once the real regions are in: is anything left over?
            for (int i = 0; i < g_count && !visited; i++) visited = !page_has_row_for(regions, &g_houses[i]);
        }
        if (present || !visited) continue;
        bool threw = false;
        TldObject *info = new_object(g_sri_class), *places = NULL;
        H->invoke(m_sri_ctor, info, NULL, &threw);
        set_str_field(info, f_sri_name, row_name);
        set_str_field(info, f_sri_scene, row_scene);
        set_str_field(info, f_sri_count, "0/1");
        H->get_field(info, f_sri_places, &places);
        if (!places && g_sai_list_class && m_sai_list_ctor) {
            places = new_object(g_sai_list_class);
            H->invoke(m_sai_list_ctor, places, NULL, &threw);
            H->set_field(info, f_sri_places, places);
        }
        void *args[] = {info};
        if (places && !threw) { H->invoke(m_sri_list_add, regions, args, &threw); added += !threw; }
        static bool logged[8];
        if (!logged[e]) {
            logged[e] = true;
            H->log("fast-travel: region row for %s %s", row_name, places && !threw ? "added to the page" : "could not be added");
        }
    }
    return added;
}

static void page_fill(void) {
    load_place_lists();
    TldObject *regions = NULL;
    H->get_field(g_log, f_log_regions, &regions);
    if (regions && page_add_regions(regions) > 0) page_fix_scrollbar(regions);
    void **region = NULL;
    int n = list_items(regions, &region), shown = 0, hidden = 0;
    if (n > MAX_PAGE_REGIONS) n = MAX_PAGE_REGIONS;
    for (int r = 0; r < n; r++) {
        TldObject *places = NULL;
        char scene[STR] = "";
        g_page_rows[r] = 0;
        if (!region[r]) continue;
        get_str_field(region[r], f_sri_scene, scene);
        H->get_field(region[r], f_sri_places, &places);
        if (!places) continue;
        H->invoke(m_sai_list_clear, places, NULL, NULL);
        int found = 0, rows = 0;
        // Discovered places first, then the ones still to find.
        bool curated = cfg_curated_only && g_catalog_count > 0;
        if (cfg_hubs && !cfg_test_mode) {
            int i = hub_house(scene);
            char name[STR + 20];
            if (i >= 0) snprintf(name, sizeof name, "%s%s", place_label(&g_houses[i]), i == g_here ? " (you are here)" : "");
            else snprintf(name, sizeof name, "No hub set");
            page_add_row(places, name, i >= 0);
            g_page_house[r][rows++] = i;
            found = i >= 0;
        }
        for (int pass = 0; pass < 2 && !(cfg_hubs && !cfg_test_mode); pass++) {
            for (int i = 0; i < g_count && rows < MAX_PAGE_ROWS; i++) {
                const House *h = &g_houses[i];
                bool here = strcmp(scene, OTHER_ROW) == 0 ? !page_has_row_for(regions, h) : strcmp(hub_region(h), scene) == 0;
                if (!here || place_discovered(h) != (pass == 0)) continue;
                int c = curated_index(h);
                // Outside test mode only curated places are listed; an
                // undiscovered one gets its "???" row from the list below.
                if (curated && !cfg_test_mode && (c < 0 || pass == 1)) continue;
                if (pass == 1 && known_no_bed(h->key)) continue;
                char name[STR + 20];
                bool sleep = h->bed || cfg_test_mode;
                snprintf(name, sizeof name, "%s%s", pass == 1 ? "???" : place_label(h),
                         i == g_here ? " (you are here)" : sleep ? "" : " (no bed)");
                page_add_row(places, name, pass == 0 && sleep);
                g_page_house[r][rows++] = pass == 0 ? i : -1;
                found += pass == 0;
            }
        }
        for (int c = 0; c < g_catalog_count && rows < MAX_PAGE_ROWS && !(cfg_hubs && !cfg_test_mode); c++) {
            if (strcmp(g_catalog[c].outdoor, scene) != 0) continue;
            bool listed = false;
            for (int i = 0; i < g_count && !listed; i++)
                listed = catalog_matches(&g_catalog[c], &g_houses[i]) && (place_discovered(&g_houses[i]) || (!curated || cfg_test_mode));
            if (listed) continue;
            page_add_row(places, "???", false);
            g_page_house[r][rows++] = -1;
        }
        g_page_rows[r] = rows;
        shown += rows;
        char count[40];
        snprintf(count, sizeof count, "%d/%d", found, rows);
        set_str_field(region[r], f_sri_count, count);
        float share = rows ? (float)found / rows : 0.0f;
        H->set_field(region[r], f_sri_percent, &share);
        if (found) { uint8_t yes = 1; H->set_field(region[r], f_sri_unlocked, &yes); }
    }
    // Places in an area the page has no region for can't be listed.
    for (int i = 0; i < g_count; i++) {
        bool listed = page_has_row_for(regions, &g_houses[i]);
        for (int r = 0; r < n && !listed; r++) {
            char scene[STR] = "";
            if (region[r]) get_str_field(region[r], f_sri_scene, scene);
            listed = strcmp(scene, OTHER_ROW) == 0;
        }
        hidden += !listed;
    }
    g_page_marker = n ? region[0] : NULL;
    static bool regions_logged;
    if (!regions_logged) {
        regions_logged = true;
        for (int r = 0; r < n; r++) {
            char scene[STR] = "";
            char shown_as[STR] = "";
            if (region[r]) get_str_field(region[r], f_sri_scene, scene);
            if (region[r] && f_sri_name) get_str_field(region[r], f_sri_name, shown_as);
            H->log("fast-travel: journal region %d is %s (\"%s\")", r, scene, shown_as);
        }
    }

    // Redraw both lists from the new rows.
    TldObject *region_rows = NULL;
    int32_t offset = 0;
    H->get_field(g_log, f_log_region_rows, &region_rows);
    H->get_field(g_log, f_log_region_offset, &offset);
    void **row = NULL;
    int visible = list_items(region_rows, &row);
    for (int i = 0; i < visible; i++) {
        if (!row[i]) continue;
        if (i + offset < 0 || i + offset >= n) {
            if (m_row_clear) H->invoke(m_row_clear, row[i], NULL, NULL); // a row left over from a removed region
            continue;
        }
        void *args[] = {region[i + offset]};
        H->invoke(m_row_set_region, row[i], args, NULL);
    }
    uint8_t new_region = 1;
    void *args[] = {&new_region};
    H->invoke(m_log_refresh_rows, g_log, args, NULL);
    H->log("fast-travel: journal page filled: %d region(s), %d row(s), %d place(s) in areas the page does not list", n,
           shown, hidden);
}

// After a hub changes, has the game build the page afresh, as it does when
// the page is opened, and fills that. Refilling the rows in place leaves the
// old ones on screen.
static void page_rebuild(void) {
    g_page_marker = NULL; // so the rebuild is not taken for a press of the button
    if (m_log_update_page) H->invoke(m_log_update_page, g_log, NULL, NULL);
    page_fill();
}

// Selects the row of the region the player is in, scrolled into view, so the
// page opens on where they are instead of on the first region.
static TldMethod *m_log_region_clicked;
static bool g_select_here;
static char g_select_scene[STR]; // a row to select instead of the player's own region

static void page_select_here(void) {
    g_select_here = false;
    if (!m_log_region_clicked) return;
    char chosen[STR];
    snprintf(chosen, STR, "%s", g_select_scene);
    g_select_scene[0] = 0;
    const char *want = *chosen ? chosen : g_here >= 0 && g_here < g_count ? hub_region(&g_houses[g_here]) : scene_is_outdoors() ? g_scene : NULL;
    if (!want || !*want) return;
    TldObject *regions = NULL, *rows = NULL;
    H->get_field(g_log, f_log_regions, &regions);
    H->get_field(g_log, f_log_region_rows, &rows);
    void **region = NULL, **unused = NULL;
    int n = list_items(regions, &region), visible = list_items(rows, &unused), r = -1;
    for (int k = 0; k < n && r < 0; k++) {
        char scene[STR] = "";
        if (region[k]) get_str_field(region[k], f_sri_scene, scene);
        if (strcmp(scene, want) == 0) r = k;
    }
    if (r < 0 || visible <= 0) return;
    int most = n > visible ? n - visible : 0;
    int32_t offset = r - 1 < 0 ? 0 : r - 1 > most ? most : r - 1, index = r - offset;
    H->set_field(g_log, f_log_region_offset, &offset);
    page_fill(); // redraws the rows from the new offset

    // Move the scrollbar to match, or the first scroll would jump back.
    TldObject *bar = NULL;
    if (f_log_region_scrollbar && m_go_components_early && g_bar_type && most > 0) {
        H->get_field(g_log, f_log_region_scrollbar, &bar);
        uint8_t on = 1;
        void *args[] = {g_bar_type, &on};
        TldObject *found = bar ? H->invoke(m_go_components_early, bar, args, NULL) : NULL;
        size_t count = found ? *(uintptr_t *)((char *)found + 0x18) : 0;
        TldObject **item = (TldObject **)((char *)found + 0x20);
        if (count && item[0]) {
            static TldMethod *set_value;
            if (!set_value) set_value = H->find_method(object_get_class(item[0]), "set_value", 1);
            float value = (float)offset / (float)most;
            void *value_args[] = {&value};
            if (set_value) H->invoke(set_value, item[0], value_args, NULL);
            H->set_field(g_log, f_log_region_offset, &offset);
        }
    }
    bool threw = false;
    void *click_args[] = {&index};
    H->invoke(m_log_region_clicked, g_log, click_args, &threw);
    // If choosing the row made the game build the list afresh, fill it again
    // so that is not taken for a press of the page's button.
    H->get_field(g_log, f_log_regions, &regions);
    n = list_items(regions, &region);
    if (n > 0 && region[0] != g_page_marker) page_fill();
    H->log("fast-travel: page opened on %s (row %d, scrolled to %d)%s", want, r, offset, threw ? " (failed)" : "");
}

static TldMethod *m_component_game_object, *m_go_components_in_children, *m_label_get_text, *m_open_map_pressed;
static TldObject *g_label_type, *g_page_title, *g_page_button, *g_page_detail;
static double g_labels_scanned_at;
static TldField *f_log_reveal;
static bool g_button_pressed, g_on_page_last_frame;
static TldObject *g_page_crumb;
static TldObject *g_page_blank[8];
static int g_page_blank_count;
static char g_page_text[400];
static const char *g_page_button_text = "Travel";

static void label_set(TldObject *label, const char *text) {
    void *args[] = {H->new_string(text)};
    H->invoke(m_label_set_text, label, args, NULL);
}

// Finds the page's own title and the "Force Reveal" button caption among the
// journal's labels, by what they say, so they can be reworded.
static void page_find_labels(void) {
    if (!m_component_game_object || !m_go_components_in_children || !m_label_get_text || !g_label_type) return;
    TldObject *go = H->invoke(m_component_game_object, g_log, NULL, NULL);
    if (!go) return;
    uint8_t inactive_too = 0;
    void *args[] = {g_label_type, &inactive_too};
    TldObject *array = H->invoke(m_go_components_in_children, go, args, NULL);
    if (!array) return;
    size_t n = *(uintptr_t *)((char *)array + 0x18);
    TldObject **label = (TldObject **)((char *)array + 0x20);
    // Once a session, every piece of text on the page is written to a file,
    // so wording that needs changing can be found without guessing.
    static int scans;
    FILE *labels_out = NULL;
    if (++scans == 3) {
        char path[1400];
        snprintf(path, sizeof path, "%s/dumps/journal-page-text.txt", H->host_dir());
        labels_out = fopen(path, "w");
    }
    for (size_t i = 0; i < n && i < 4000; i++) {
        if (!label[i] || label[i] == g_page_crumb || label[i] == g_page_title || label[i] == g_page_button || label[i] == g_page_detail) continue;
        char text[STR] = "";
        TldObject *str = H->invoke(m_label_get_text, label[i], NULL, NULL);
        copy_str(text, str);
        bool title = strcasecmp(text, "Surveyed Locations") == 0, button = strcasestr(text, "Force Reveal") != NULL;
        bool detail = !title && strcasestr(text, "Surveyed locations in") != NULL;
        // Text that belongs to the game's own page and has no place on ours:
        // the "Collections" (and ">") in front of the title, and the note
        // about the Faithful Cartographer achievement.
        size_t len = strlen(text);
        while (len && (text[len - 1] == ' ' || text[len - 1] == '\n')) len--;
        bool crumb = strncasecmp(text, "Collections", 11) == 0 && len < 24;
        bool arrow = len == 1 && (text[0] == '>' || text[0] == '/');
        bool note = strcasestr(text, "Cartographer") != NULL;
        if (labels_out) fprintf(labels_out, "%s\n", text);
        if (crumb) {
            // The arrow after it is a picture, so this stays as the first
            // half of the heading: "Fast Travel > Locations".
            if (!g_page_crumb) H->log("fast-travel: journal heading prefix found: \"%s\"", text);
            g_page_crumb = label[i];
            continue;
        }
        if (arrow || note) {
            bool have = false;
            for (int k = 0; k < g_page_blank_count; k++) have = have || g_page_blank[k] == label[i];
            if (!have && g_page_blank_count < 8) {
                g_page_blank[g_page_blank_count++] = label[i];
                H->log("fast-travel: journal text to hide: \"%s\"", text);
            }
            continue;
        }
        if (!title && !button && !detail) continue;
        if (title) g_page_title = label[i];
        else if (detail) g_page_detail = label[i];
        else g_page_button = label[i];
        H->log("fast-travel: journal %s label found: \"%s\"", title ? "title" : detail ? "description" : "button", text);
    }
    if (labels_out) fclose(labels_out);
}

// The game rewrites these captions every frame, so the text is only stored
// here; page_apply_text puts it on screen after the game has had its turn.
static void page_header(const char *text) { snprintf(g_page_text, sizeof g_page_text, "%s", text); }

static bool g_page_button_live = true; // false: the button is shown greyed, pressing it explains why

// The game's "you can't do that" sound.
static void error_sound(void) {
    static TldMethod *play;
    static bool tried;
    if (!tried) {
        tried = true;
        void *k = class_named("GameAudioManager");
        if (k) play = H->find_method(k, "PlayGUIError", 0);
    }
    if (play) H->invoke(play, NULL, NULL, NULL);
}

// Greys the button's caption while it can't be used, as the game does.
static void page_button_look(void) {
    static TldMethod *get_color, *set_color;
    static TldObject *seen;
    static float normal[4];
    if (!g_page_button) return;
    if (!get_color) get_color = H->find_method(object_get_class(g_page_button), "get_color", 0);
    if (!set_color) set_color = H->find_method(object_get_class(g_page_button), "set_color", 1);
    if (!get_color || !set_color) return;
    if (seen != g_page_button) {
        TldObject *boxed = H->invoke(get_color, g_page_button, NULL, NULL);
        if (!boxed) return;
        memcpy(normal, H->unbox(boxed), sizeof normal);
        seen = g_page_button;
    }
    float colour[4] = {normal[0], normal[1], normal[2], normal[3]};
    if (!g_page_button_live) { colour[0] *= 0.4f; colour[1] *= 0.4f; colour[2] *= 0.4f; }
    void *args[] = {colour};
    H->invoke(set_color, g_page_button, args, NULL);
}

static void page_apply_text(void) {
    if (!g_journal_mode || !g_page_turned || !g_log || !*g_page_text) return;
    int32_t state = -1;
    H->get_field(g_log, f_log_state, &state);
    if (state != g_state_cartography || !call_bool(m_log_is_enabled, g_log, NULL)) return;
    double now = now_seconds();
    // Keep looking for a few seconds: some text only appears once a region is chosen.
    if (now - g_labels_scanned_at > 0.5 && (!g_page_title || !g_page_button || !g_page_detail || now - g_journal_opened_at < 30.0)) {
        g_labels_scanned_at = now;
        page_find_labels();
    }
    if (g_page_button) { label_set(g_page_button, g_page_button_text); page_button_look(); }
    // The title is fixed; the line of description under it carries the trip.
    if (g_page_title) label_set(g_page_title, g_page_crumb ? "Locations" : "Fast Travel locations");
    if (g_page_crumb) label_set(g_page_crumb, "Fast Travel");
    for (int k = 0; k < g_page_blank_count; k++) label_set(g_page_blank[k], "");
    if (g_page_detail) label_set(g_page_detail, g_page_text);
}

static TldObject *journal_panel(void) {
    int include_inactive = 1;
    void *args[] = {g_log_type, &include_inactive};
    return H->invoke(m_find_object_inactive, NULL, args, NULL);
}

static void journal_begin(void);

// Opens the Journal on the borrowed page. False when it can't be done.
static bool journal_open(void) {
    if (!g_journal_ok || !(g_log = journal_panel())) return false;
    int32_t state = g_state_cartography;
    void *args[] = {&state};
    bool threw = false;
    H->invoke(m_log_enable_radial, g_log, args, &threw);
    if (threw) { H->log("fast-travel: the journal page failed to open"); return false; }
    journal_begin();
    H->log("fast-travel: journal opened as the destination picker");
    return true;
}

static void journal_begin(void) {
    g_journal_mode = true;
    g_page_turned = false;
    g_button_pressed = g_on_page_last_frame = false;
    g_page_blank_count = 0;
    g_page_crumb = NULL;
    g_page_text[0] = 0;
    g_page_title = g_page_button = g_page_detail = NULL; // found again each time: the journal may rebuild them
    g_labels_scanned_at = 0.0;
    g_journal_opened_at = now_seconds();
    g_page_marker = NULL;
    g_select_here = true;
}

static bool journal_wanted(void) { return cfg_picker_journal && g_journal_ok; }

// The menu entry opened the Journal itself. Called after the game's updates,
// so the page is turned to ours before the frame is drawn.
static void journal_adopt(void) {
    if (!g_entry_opens_journal || g_journal_mode || !journal_wanted()) return;
    double now = now_seconds();
    bool from_hub_entry = now - g_hub_hovered_at <= 0.5 && g_hub_hovered_at > g_ours_hovered_at;
    if (now - g_ours_hovered_at > 0.5 && !from_hub_entry) return;
    TldObject *log = journal_panel();
    if (!log || !call_bool(m_log_is_enabled, log, NULL)) return;
    g_log = log;
    g_ours_hovered_at = g_hub_hovered_at = -100.0;
    g_hub_menu_pending = from_hub_entry;
    journal_begin();
    int32_t state = -1;
    bool threw = false;
    H->get_field(g_log, f_log_state, &state);
    g_page_from = state;
    if (state != g_state_cartography) {
        H->invoke(m_log_cartography_button, g_log, NULL, &threw);
        H->get_field(g_log, f_log_state, &state);
    }
    travel_blocker();
    log_position();
    H->log("fast-travel: journal opened by the menu entry, page %d to %d%s", g_page_from, state, threw ? " (failed)" : "");
}

static char g_last_scene[STR]; // the region row selected most recently
static double g_last_scene_at;

// After the game's own update, before the frame is drawn. A press of the
// page's button makes the game build the page afresh, which drops the
// selection. Catching that here, in the same frame, and putting the page back
// as it was means the reset is never shown.
static void journal_late(void) {
    if (!g_journal_mode || !g_page_turned || !g_log || !g_page_marker || !g_on_page_last_frame) return;
    int32_t state = -1;
    H->get_field(g_log, f_log_state, &state);
    if (state != g_state_cartography || !call_bool(m_log_is_enabled, g_log, NULL)) return;
    TldObject *regions = NULL;
    H->get_field(g_log, f_log_regions, &regions);
    void **region = NULL;
    int n = list_items(regions, &region);
    if (n <= 0 || region[0] == g_page_marker) return;
    g_button_pressed = true;
    page_fill();
    if (*g_last_scene && now_seconds() - g_last_scene_at < 1.5) {
        snprintf(g_select_scene, STR, "%s", g_last_scene);
        page_select_here();
    }
}

// The page's button is the game's Force Reveal toggle: a click rebuilds the
// whole page, which is seen as a flicker. While the page is ours, the button's
// list of things to do on a click is made to look empty, and the click is
// read off the button's own state instead (pressed, then released while the
// pointer is still on it). The list is put back when the Journal closes.
static TldObject *g_click_list, *g_click_button;
static int32_t g_click_saved;

static void page_button_unmute(void) {
    if (!g_click_list) return;
    *(int32_t *)((char *)g_click_list + 0x18) = g_click_saved; // List<T>._size
    g_click_list = g_click_button = NULL;
}

// Returns true on the frame the button is clicked.
static bool page_button_clicked(void) {
    static TldField *f_button_object, *f_on_click;
    static TldObject *button_type;
    static TldMethod *get_state;
    static int32_t last_state;
    static bool tried, logged;
    if (!tried) {
        tried = true;
        void *k = class_named("UIButton");
        f_button_object = H->find_field(object_get_class(g_log), "m_ForceRevealButton");
        if (k) {
            f_on_click = H->find_field(k, "onClick");
            get_state = H->find_method(k, "get_state", 0);
            button_type = H->type_object(k);
        }
    }
    if (!f_button_object || !f_on_click || !get_state || !button_type || !m_go_components_early) return false;
    if (!g_click_button) {
        TldObject *object = NULL;
        H->get_field(g_log, f_button_object, &object);
        uint8_t inactive = 1;
        void *args[] = {button_type, &inactive};
        TldObject *found = object ? H->invoke(m_go_components_early, object, args, NULL) : NULL;
        size_t count = found ? *(uintptr_t *)((char *)found + 0x18) : 0;
        TldObject **item = (TldObject **)((char *)found + 0x20);
        if (!count || !item[0]) return false;
        TldObject *list = NULL;
        H->get_field(item[0], f_on_click, &list);
        if (!list) return false;
        g_click_button = item[0];
        g_click_list = list;
        g_click_saved = *(int32_t *)((char *)list + 0x18);
        *(int32_t *)((char *)list + 0x18) = 0;
        last_state = 0;
        if (!logged) { logged = true; H->log("fast-travel: the page's button no longer rebuilds the page (%d action(s) set aside)", g_click_saved); }
    }
    TldObject *boxed = H->invoke(get_state, g_click_button, NULL, NULL);
    int32_t state = boxed ? *(int32_t *)H->unbox(boxed) : 0;
    bool clicked = last_state == 2 && state == 1; // pressed, then released over the button
    last_state = state;
    return clicked;
}

// Runs every frame. Returns true while the Journal is the picker.
static bool journal_update(double now) {
    if (!g_journal_mode) { page_button_unmute(); return false; }
    if (!call_bool(m_log_is_enabled, g_log, NULL)) {
        if (now - g_journal_opened_at < 0.6) return true; // still opening
        g_journal_mode = false;
        page_button_unmute();
        H->log("fast-travel: journal closed");
        return false;
    }
    int32_t state = -1, survey = 0, region_index = 0, region_offset = 0, place_index = 0, place_offset = 0;
    H->get_field(g_log, f_log_state, &state);
    if (state != g_state_cartography) {
        // The journal opens on its first page whatever page is asked for, so
        // turn to ours once, the way its own tab button does. After that the
        // player is free to look at other pages.
        if (!g_page_turned && now - g_journal_opened_at > 0.15) {
            g_page_turned = true;
            bool threw = false;
            H->invoke(m_log_cartography_button, g_log, NULL, &threw);
            H->get_field(g_log, f_log_state, &state);
            H->log("fast-travel: turned the journal from page %d to ours: now page %d%s", g_page_from, state, threw ? " (failed)" : "");
        } else if (!g_page_turned) {
            g_page_from = state;
        }
        g_on_page_last_frame = false;
        return true;
    }
    g_page_turned = true;
    TldObject *regions = NULL;
    H->get_field(g_log, f_log_regions, &regions);
    void **region = NULL;
    int n = list_items(regions, &region);
    if (n > 0 && region[0] != g_page_marker) {
        g_button_pressed = g_page_marker != NULL && g_on_page_last_frame;
        page_fill();
    }
    if (page_button_clicked()) g_button_pressed = true;
    if (g_select_here && !g_button_pressed) page_select_here();
    g_on_page_last_frame = true;

    H->get_field(g_log, f_log_survey_state, &survey);
    H->get_field(g_log, f_log_region_index, &region_index);
    H->get_field(g_log, f_log_region_offset, &region_offset);
    H->get_field(g_log, f_log_place_index, &place_index);
    H->get_field(g_log, f_log_place_offset, &place_offset);
    int r = region_index + region_offset, row = place_index + place_offset, pick = -1;
    bool in_places = survey == 2 && r >= 0 && r < MAX_PAGE_REGIONS && row >= 0 && row < g_page_rows[r];
    if (in_places) pick = g_page_house[r][row];
    // With one hub a region, choosing the region is choosing its hub.
    bool hubs = cfg_hubs && !cfg_test_mode, region_chosen = r >= 0 && r < MAX_PAGE_REGIONS && r < n && g_page_rows[r] > 0;
    if (hubs && survey >= 1 && region_chosen) { pick = g_page_house[r][0]; in_places = true; }
    // A press of the page's button rebuilds the page and resets what is
    // selected, so on that frame the place is the one selected just before.
    static int last_pick = -1;
    static double last_pick_at;
    if (g_button_pressed) {
        pick = last_pick >= 0 && last_pick < g_count && now - last_pick_at < 0.5 ? last_pick : -1;
        in_places = pick >= 0;
    }

    static int last_r = -9, last_row = -9, last_survey = -9;
    if (r != last_r || row != last_row || survey != last_survey) {
        H->log("fast-travel: journal selection: list %d, region %d+%d, place %d+%d -> %s", survey, region_index,
               region_offset, place_index, place_offset, pick >= 0 ? g_houses[pick].key : in_places ? "???" : "none");
        last_r = r; last_row = row; last_survey = survey;
    }

    House here;
    bool origin = trip_origin(&here), can_go = false, can_set = false, can_undo = false;
    char msg[400];
    // The menu's hub entry was chosen: do what it said, then show the page.
    bool menu_set = false;
    if (g_hub_menu_pending) {
        g_hub_menu_pending = false;
        if (hubs && g_here >= 0 && is_hub(&g_houses[g_here])) {
            if (hub_can_undo(&g_houses[g_here])) {
                undo_hub(&g_houses[g_here]);
                hud("Fast travel hub undone");
                H->log("fast-travel: hub undone from the menu");
                page_rebuild();
                g_select_here = true;
                return true;
            }
        } else if (hubs) {
            menu_set = true;
        }
    }
    if (hubs && !origin) {
        // Not standing in a hub: this page is where one is set.
        const House *at = g_here >= 0 ? &g_houses[g_here] : NULL;
        bool listed = false;
        for (int k = 0; at && k < n && !listed; k++) {
            char scene[STR] = "";
            if (region[k]) get_str_field(region[k], f_sri_scene, scene);
            listed = *at->outdoor && strcmp(hub_region(at), scene) == 0;
        }
        int old = at && listed ? hub_house(hub_region(at)) : -1;
        float wait = at && listed ? hub_days_left(hub_region(at)) : 0.0f;
        if (!at) {
            snprintf(msg, sizeof msg, "Fast travel runs between your hubs, one in each region. Go inside a place to make it a hub.");
        } else if (!listed) {
            snprintf(msg, sizeof msg, "This area cannot have a hub.");
        } else if (wait > 0.0f) {
            snprintf(msg, sizeof msg, "This region's hub is %s. It can be moved here in %.0f day(s).",
                     old >= 0 ? place_label(&g_houses[old]) : "set elsewhere", ceilf(wait));
        } else if (old >= 0) {
            snprintf(msg, sizeof msg, "This region's hub is %s. Press Set Hub to move it to %s. You have %.0f hours to undo it.", place_label(&g_houses[old]),
                     place_label(at), cfg_hub_grace_hours);
            can_set = true;
        } else {
            snprintf(msg, sizeof msg, "This region has no hub. Press Set Hub to make %s the hub. You have %.0f hours to undo it.", place_label(at),
                     cfg_hub_grace_hours);
            can_set = true;
        }
    } else if (hubs && pick < 0 && in_places) {
        snprintf(msg, sizeof msg, "No hub in this region yet. Go inside a place there and open this page to set one.");
    } else if (hubs && pick < 0) {
        snprintf(msg, sizeof msg, "Choose a region, then Travel.");
    } else if (hubs && pick == g_here) {
        can_undo = hub_can_undo(&g_houses[g_here]);
        if (can_undo) snprintf(msg, sizeof msg, "You are here. This is the region's new hub. Press Undo Hub to take that back.");
        else snprintf(msg, sizeof msg, "You are here. This is the region's hub.");
    } else if (!origin) {
        snprintf(msg, sizeof msg, "Fast travel only works from inside a fast travel location.");
    } else if (pick >= 0 && pick == g_here) {
        snprintf(msg, sizeof msg, "You are here.");
    } else if (pick >= 0 && can_travel_to(&here, pick) && travel_blocker()) {
        snprintf(msg, sizeof msg, "%s", travel_blocker());
    } else if (pick >= 0 && can_travel_to(&here, pick)) {
        char gear[STR] = "";
        cost_item(gear);
        TripPlan p = plan_trip(&here, &g_houses[pick]);
        char cost[160] = "";
        if (cfg_count > 0) snprintf(cost, sizeof cost, ", %d %s", cfg_count, gear_label(gear));
        if (cfg_test_mode) snprintf(msg, sizeof msg, "%s. Test mode: free, no time passes.", place_label(&g_houses[pick]));
        else snprintf(msg, sizeof msg, "%s: %.1f hours. Needs %.0f kcal of food, %.2f L of water%s.", place_label(&g_houses[pick]), p.hours,
                 p.kcal_need, p.litres_need, cost);
        can_go = true;
    } else if (pick >= 0 && !g_houses[pick].bed) {
        snprintf(msg, sizeof msg, "No bed there. Leave a bed or bedroll in it to travel there.");
    } else if (in_places) {
        snprintf(msg, sizeof msg, "Not discovered yet. Visit it first.");
    } else {
        snprintf(msg, sizeof msg, "Choose a region, then a place, then Travel.");
    }
    page_header(msg);
    g_page_button_text = hubs && !origin ? "Set Hub" : can_undo ? "Undo Hub" : "Travel";

    // The page's "Force Reveal" button, now "Travel". All the game does with
    // it is rebuild the page, which also clears the selection, so a rebuild
    // while the page stays open is the press, and the place travelled to is
    // the one that was selected just before.
    if (pick >= 0) { last_pick = pick; last_pick_at = now; }
    g_page_button_live = can_go || can_undo || can_set;
    // The row selected just now, to go back to after a press that did nothing.
    if (!g_button_pressed && survey >= 1 && r >= 0 && r < n && region[r]) {
        get_str_field(region[r], f_sri_scene, g_last_scene);
        g_last_scene_at = now;
    }
    bool travel_pressed = H->key_down(cfg_key_go);
    if (g_button_pressed) {
        g_button_pressed = false;
        travel_pressed = true;
        H->log("fast-travel: travel button pressed");
    }
    if ((travel_pressed || menu_set) && hubs && !origin) {
        if (!can_set) {
            error_sound();
            hud_now(msg);
            H->log("fast-travel: set hub refused: %s", msg);
        } else {
            set_hub(&g_houses[g_here]);
            char done[STR + 40];
            snprintf(done, sizeof done, "Fast travel hub set: %s", place_label(&g_houses[g_here]));
            hud(done);
            H->log("fast-travel: hub set to %s%s", g_houses[g_here].key, menu_set ? " from the menu" : "");
            page_rebuild();
            g_select_here = true;
        }
        return true;
    }
    if (travel_pressed && can_undo) {
        undo_hub(&g_houses[g_here]);
        hud("Fast travel hub undone");
        page_rebuild();
        g_select_here = true;
        return true;
    }
    if (travel_pressed && !can_go) {
        // Say why, the way the game does for an action it refuses, and put
        // the selection back where it was: the press reset it.
        error_sound();
        hud_now(msg);
        H->log("fast-travel: travel refused: %s", msg);
    }
    if (can_go && travel_pressed) {
        g_selected = pick;
        g_journal_mode = false;
        uint8_t off = 0;
        void *args[] = {&off};
        H->invoke(m_log_enable, g_log, args, NULL);
        g_go_at = now + 0.4; // let the journal close first
        H->log("fast-travel: journal pick: %s", g_houses[pick].key);
    }
    return true;
}

static void journal_setup(const char *game) {
    TldClass *log = H->find_class(game, "", "Panel_Log"), *sri = H->find_class(game, "", "SurveyRegionInfo");
    TldClass *sai = H->find_class(game, "", "SurveyAchievementInfo"), *row = H->find_class(game, "", "SurveyRegionListItem");
    TldClass *states = H->find_class(game, "", "PanelLogState");
    if (!log || !sri || !sai || !row) { H->log("fast-travel: journal page unavailable, the map is the picker"); return; }
    TldField *cartography = states ? H->find_field(states, "Cartography") : NULL;
    if (cartography) H->get_static(cartography, &g_state_cartography);
    g_log_type = H->type_object(log);
    g_sai_class = sai;
    m_log_enable_radial = H->find_method(log, "EnableFromRadial", 1);
    m_log_is_enabled = H->find_method(log, "IsEnabled", 0);
    m_log_enable = H->find_method(log, "Enable", 1);
    m_log_cartography_button = H->find_method(log, "OnCartographyButton", 0);
    m_log_refresh_rows = H->find_method(log, "RefreshAchievementListForSelectedRegion", 1);
    m_log_update_page = H->find_method(log, "UpdateCartographyPage", 0);
    m_log_region_clicked = H->find_method(log, "OnSurveyRegionClicked", 1);
    if (!m_log_update_page) H->log("fast-travel: the journal page cannot be rebuilt on demand");
    m_row_set_region = H->find_method(row, "SetRegionInfo", 1);
    m_row_clear = H->find_method(row, "Clear", 0);
    m_sai_ctor = H->find_method(sai, ".ctor", 0);
    g_sri_class = sri;
    f_log_region_scrollbar = H->find_field(log, "m_SurveyListRegionScrollbar");
    f_log_region_rows_early = H->find_field(log, "m_SurveyRegionDisplayList");
    TldClass *bar = H->find_class(NULL, "", "UIProgressBar");
    TldClass *go_class = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "GameObject");
    if (bar) { f_bar_steps = H->find_field(bar, "numberOfSteps"); g_bar_type = H->type_object(bar); }
    if (go_class) {
        m_go_set_active = H->find_method(go_class, "SetActive", 1);
        m_go_components_early = H->find_method_sig(go_class, "GetComponentsInChildren", "System.Type,System.Boolean");
    }
    H->log("fast-travel: region list scrollbar %s", f_log_region_scrollbar && f_bar_steps && m_go_set_active && m_go_components_early ? "can be resized" : "cannot be resized");
    m_sri_ctor = H->find_method(sri, ".ctor", 0);
    f_sri_name = H->find_field(sri, "m_RegionName");
    f_log_regions = H->find_field(log, "m_SurveyRegionList");
    f_log_region_rows = H->find_field(log, "m_SurveyRegionDisplayList");
    f_log_region_index = H->find_field(log, "m_CurrentSurveyRegionIndex");
    f_log_place_index = H->find_field(log, "m_CurrentSurveyAchievementIndex");
    f_log_region_offset = H->find_field(log, "m_SurveyRegionIndexOffset");
    f_log_place_offset = H->find_field(log, "m_SurvayAchievementIndexOffset");
    f_log_survey_state = H->find_field(log, "m_SurveyState");
    f_log_state = H->find_field(log, "m_State");
    f_log_header = H->find_field(log, "m_PageHeader");
    f_log_reveal = H->find_field(log, "m_ForceReveal");
    f_sri_scene = H->find_field(sri, "m_SceneName");
    f_sri_count = H->find_field(sri, "m_numComplete");
    f_sri_percent = H->find_field(sri, "m_CompletePercent");
    f_sri_unlocked = H->find_field(sri, "m_IsUnlocked");
    f_sri_places = H->find_field(sri, "m_Achievements");
    f_sai_name = H->find_field(sai, "m_AchievementName");
    f_sai_done = H->find_field(sai, "m_Completed");
    TldClass *component = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Component");
    TldClass *game_object = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "GameObject");
    TldClass *label = H->find_class(NULL, "", "UILabel"), *input = H->find_class(game, "", "InputManager");
    if (component) m_component_game_object = H->find_method(component, "get_gameObject", 0);
    if (game_object) m_go_components_in_children = H->find_method_sig(game_object, "GetComponentsInChildren", "System.Type,System.Boolean");
    if (label) { m_label_get_text = H->find_method(label, "get_text", 0); g_label_type = H->type_object(label); }
    if (input) m_open_map_pressed = H->find_method(input, "GetOpenMapPressed", 1);
    H->log("fast-travel: journal page wording %s, travel button %s",
           m_component_game_object && m_go_components_in_children && m_label_get_text ? "can be changed" : "cannot be changed",
           f_log_reveal ? "available" : "unavailable");
    void *(*field_type)(void *) = H->il2cpp_symbol("il2cpp_field_get_type");
    void *(*class_from_type)(void *) = H->il2cpp_symbol("il2cpp_class_from_type");
    if (f_sri_places && field_type && class_from_type) g_sai_list_class = class_from_type(field_type(f_sri_places));
    if (g_sai_list_class) {
        m_sai_list_add = H->find_method(g_sai_list_class, "Add", 1);
        m_sai_list_clear = H->find_method(g_sai_list_class, "Clear", 0);
        m_sai_list_ctor = H->find_method(g_sai_list_class, ".ctor", 0);
    }
    if (f_log_regions && field_type && class_from_type) g_sri_list_class = class_from_type(field_type(f_log_regions));
    if (g_sri_list_class) {
        m_sri_list_add = H->find_method(g_sri_list_class, "Add", 1);
    }
    g_journal_ok = g_log_type && m_log_cartography_button && m_log_enable_radial && m_log_is_enabled && m_log_enable && m_log_refresh_rows &&
                   m_row_set_region && m_sai_ctor && m_sai_list_add && m_sai_list_clear && f_log_regions &&
                   f_log_region_rows && f_log_region_index && f_log_place_index && f_log_region_offset &&
                   f_log_place_offset && f_log_survey_state && f_log_state && f_log_header && f_log_reveal && f_sri_scene &&
                   f_sri_count && f_sri_percent && f_sri_unlocked && f_sri_places && f_sai_name && f_sai_done &&
                   m_find_object_inactive && m_label_set_text;
    H->log("fast-travel: journal page %s (page number %d)", g_journal_ok ? "ready" : "unavailable, the map is the picker",
           g_state_cartography);
}

// Runs every frame. Returns true while the map is being used as the picker.
static bool menu_update(double now) {
    if (!g_menu_ok) return false;
    if (g_go_at > 0.0 && now >= g_go_at) {
        g_go_at = 0.0;
        if (in_game()) request_trip();
        return true;
    }
    if (g_journal_open_at > 0.0 && now >= g_journal_open_at) {
        g_journal_open_at = 0.0;
        if (!in_game() || !journal_open()) hud("Fast travel: the journal page is not available");
    }
    if (journal_update(now)) return true;
    if (now - g_last_find > 0.25) {
        g_last_find = now;
        g_radial = find_panel(g_radial_type);
        g_map = find_panel(g_map_type);
    }
    if (g_radial && call_bool(m_rad_enabled, g_radial, NULL)) radial_update(now);

    // Changing region can close and reopen the map for a moment, so the
    // picker stays armed for a few seconds after the map goes away.
    static double picker_until = -100.0;
    bool open = g_map && call_bool(m_map_enabled, g_map, NULL);
    if (open && !g_map_was_open) {
        g_map_mode = (!g_entry_opens_journal && now - g_ours_hovered_at < 2.0) || now < picker_until;
        g_map_last_icon = (void *)-1;
        H->log("fast-travel: map opened%s", g_map_mode ? " as the destination picker" : " (ordinary map)");
        // The menu entry opens the map; with the journal as the picker, the
        // map is closed again and the journal page takes its place.
        if (g_map_mode && cfg_picker_journal && g_journal_ok && journal_panel()) {
            g_map_mode = false;
            picker_until = -100.0;
            H->invoke(m_map_cancel, g_map, NULL, NULL);
            g_journal_open_at = now + 0.25;
            open = false;
        }
    }
    if (!open && g_map_was_open) {
        if (g_map_mode) picker_until = now + 4.0;
        H->log("fast-travel: map closed%s", g_map_mode ? ", picker stays armed for 4 s" : "");
        g_map_mode = false;
    }
    if (open && g_map_mode) picker_until = -100.0;
    g_map_was_open = open;
    if (g_map_mode) map_update();
    return g_map_mode || g_go_at > 0.0 || g_journal_open_at > 0.0;
}

// -------------------------------------------------------------- travel pack
//
// Packing for a trip happens in the game's own container screen. A
// temporary, empty container named for the trip is opened; the player moves
// in food, water and the cost item, then presses the go key.
//   - The cost item must be in the pack, or there is no trip.
//   - Food and water are used up only as far as the trip needs them. What
//     they cover is credited back to the body after the time has passed, so
//     a well packed trip leaves hunger and thirst where they were and a
//     badly packed one is paid for by the body.
//   - Everything left over goes back to the inventory.
// The container is never saved, so it is always emptied before it closes.

static bool g_pack_ok, g_pack_open;
static TldClass *g_go_class;
static void *g_gear_list_class;
static TldClass *g_container_class;
static TldField *f_panel_capacity_label;
static TldObject *g_container_type, *g_container_panel_type, *g_pack, *g_pack_go, *g_pack_panel;
static TldMethod *m_go_ctor, *m_go_add_component, *m_panel_set_container, *m_panel_enable3, *m_panel_is_enabled;
static TldMethod *m_panel_take_all, *m_panel_done, *m_container_is_empty, *m_container_num_gear;
static TldMethod *m_container_get_items, *m_container_destroy_gear, *m_list_ctor;
static TldField *f_con_no_save, *f_con_inspected, *f_con_rolled, *f_con_capacity, *f_panel_nameplate;
static TldField *f_gear_food, *f_gear_water, *f_gear_stack, *f_food_calories, *f_stack_units, *f_water_volume;
static char g_pack_scene[STR];
static TripPlan g_pack_plan;
static char g_pack_gear[STR];

enum { LITRE = 1000000000 }; // volumes are whole billionths of a litre

static int pack_items(void ***items) {
    void *(*object_new)(void *) = (void *(*)(void *))H->il2cpp_symbol("il2cpp_object_new");
    TldObject *list = object_new(g_gear_list_class);
    bool threw = false;
    H->invoke(m_list_ctor, list, NULL, &threw);
    void *args[] = {list};
    if (!threw) H->invoke(m_container_get_items, g_pack, args, &threw);
    return threw ? 0 : list_items(list, items);
}

static int stack_units(TldObject *gear) {
    TldObject *stack = NULL;
    int32_t units = 1;
    H->get_field(gear, f_gear_stack, &stack);
    if (stack && f_stack_units) H->get_field(stack, f_stack_units, &units);
    return units < 1 ? 1 : units;
}

static TldMethod *m_pm_add_item, *m_container_remove_gear, *m_inv_add_water, *m_water_quality;

// What the pack holds: food calories, litres of water, and cost items.
static void pack_tally(float *kcal, float *litres, int *cost) {
    *kcal = *litres = 0.0f;
    *cost = 0;
    if (*g_pack_gear) {
        void *args[] = {H->new_string(g_pack_gear)};
        TldObject *n = H->invoke(m_container_num_gear, g_pack, args, NULL);
        if (n) *cost = *(int *)H->unbox(n);
    }
    void **items = NULL;
    int count = pack_items(&items);
    for (int i = 0; i < count; i++) {
        TldObject *gear = items[i], *food = NULL, *water = NULL;
        if (!gear) continue;
        H->get_field(gear, f_gear_food, &food);
        H->get_field(gear, f_gear_water, &water);
        if (water) {
            int64_t volume = 0;
            H->get_field(water, f_water_volume, &volume);
            if (volume > 0 && volume <= 1000LL * LITRE) *litres += (float)((double)volume / LITRE);
        } else if (food) {
            float each = get_float(food, f_food_calories);
            if (each > 0.0f) *kcal += each * stack_units(gear);
        }
    }
}

// Empties the pack, item by item, the way the screen's own buttons do. With
// use set, the trip's food and water are taken out of it on the way; all the
// rest goes back to the inventory. Nothing is used unless it is also handed
// back in the same pass, so a failure cannot eat supplies twice.
static void pack_settle(bool use) {
    float need_kcal = use ? g_pack_plan.kcal_need : 0.0f, need_litres = use ? g_pack_plan.litres_need : 0.0f;
    TldObject *pm = H->invoke(m_get_player_manager, NULL, NULL, NULL);
    TldObject *inv = H->invoke(m_get_inventory, NULL, NULL, NULL);
    void **items = NULL;
    int count = pack_items(&items), returned = 0;
    for (int i = 0; i < count && pm && inv; i++) {
        TldObject *gear = items[i], *food = NULL, *water = NULL;
        if (!gear) continue;
        H->get_field(gear, f_gear_food, &food);
        H->get_field(gear, f_gear_water, &water);
        void *gear_args[] = {gear};
        if (water) {
            // Water is a volume, not an object: pour what is left into the
            // player's supply and remove the pack's own.
            int64_t volume = 0;
            H->get_field(water, f_water_volume, &volume);
            if (volume < 0 || volume > 1000LL * LITRE) volume = 0;
            float have = (float)((double)volume / LITRE), take = fminf(have, need_litres);
            int64_t left = volume - (int64_t)((double)take * LITRE);
            need_litres -= take;
            if (take > 0.0f) H->log("fast-travel: used %.2f L of packed water", take);
            if (left > 0) {
                TldObject *q = H->invoke(m_water_quality, water, NULL, NULL);
                int32_t quality = q ? *(int32_t *)H->unbox(q) : 0;
                void *water_args[] = {&left, &quality};
                H->invoke(m_inv_add_water, inv, water_args, NULL);
            }
            H->invoke(m_container_destroy_gear, g_pack, gear_args, NULL);
            continue;
        }
        if (food && need_kcal > 0.0f) {
            float each = get_float(food, f_food_calories);
            int units = stack_units(gear);
            if (each > 0.0f && each * units <= need_kcal) { // all of it
                need_kcal -= each * units;
                H->invoke(m_container_destroy_gear, g_pack, gear_args, NULL);
                H->log("fast-travel: used a whole packed food item (%.0f kcal)", each * units);
                continue;
            }
            if (each > 0.0f && units > 1) { // whole units of a stack
                int32_t eat = (int32_t)ceilf(need_kcal / each), left = units - eat;
                TldObject *stack = NULL;
                H->get_field(gear, f_gear_stack, &stack);
                H->set_field(stack, f_stack_units, &left);
                H->log("fast-travel: used %d of %d from a packed stack", eat, units);
                need_kcal = 0.0f;
            } else if (each > 0.0f) { // part of one item
                float left = each - need_kcal;
                H->set_field(food, f_food_calories, &left);
                H->log("fast-travel: used %.0f kcal of a %.0f kcal packed item", need_kcal, each);
                need_kcal = 0.0f;
            }
        }
        uint8_t no = 0, to_inventory = 1;
        void *add_args[] = {gear, &no, &no};
        H->invoke(m_pm_add_item, pm, add_args, NULL);
        void *remove_args[] = {gear, &to_inventory};
        H->invoke(m_container_remove_gear, g_pack, remove_args, NULL);
        returned++;
    }
    if (use) {
        g_credit_kcal = g_pack_plan.kcal_need - fmaxf(need_kcal, 0.0f);
        g_credit_water = g_pack_plan.litres_need > 0.0f ? 1.0f - fmaxf(need_litres, 0.0f) / g_pack_plan.litres_need : 0.0f;
    }
    H->log("fast-travel: pack emptied, %d item(s) back in the inventory%s", returned,
           call_bool(m_container_is_empty, g_pack, NULL) ? "" : " (the game still counts something in it)");
}

static char g_pack_line[240];
static TldObject *g_pick_water_type, *g_pick_units_type;
static double g_pack_away_since;

// Shown where the screen normally gives the container's weight. The game
// rewrites that label, so pack_update puts the line back every frame.
static void pack_title(const char *text) {
    snprintf(g_pack_line, sizeof g_pack_line, "%s", text);
    TldField *labels[] = {f_panel_capacity_label};
    for (int i = 0; i < 1; i++) {
        TldObject *label = NULL;
        if (labels[i]) H->get_field(g_pack_panel, labels[i], &label);
        if (!label) continue;
        void *args[] = {H->new_string(text)};
        H->invoke(m_label_set_text, label, args, NULL);
    }
}

static bool pack_show(void) {
    int64_t roomy = 1000LL * 1000000000; // weights are whole billionths of a kilogram
    H->set_field(g_pack, f_con_capacity, &roomy);
    // No name: the tally sits on the same row and a name runs under it.
    void *args[] = {g_pack, H->new_string(" ")};
    bool threw = false;
    H->invoke(m_panel_set_container, g_pack_panel, args, &threw);
    uint8_t yes = 1;
    void *enable_args[] = {&yes, &yes, NULL};
    if (!threw) H->invoke(m_panel_enable3, g_pack_panel, enable_args, &threw);
    g_pack_open = !threw;
    if (threw) H->log("fast-travel: travel pack screen failed to open");
    return g_pack_open;
}

// Opens the pack for the selected trip. False when it can't be used.
static bool pack_open(const TripPlan *plan, const char *gear) {
    if (!g_pack_ok) return false;
    int include_inactive = 1;
    void *find_args[] = {g_container_panel_type, &include_inactive};
    g_pack_panel = H->invoke(m_find_object_inactive, NULL, find_args, NULL);
    if (!g_pack_panel) { H->log("fast-travel: no container screen yet, travelling without the pack"); return false; }
    if (!g_pack || strcmp(g_pack_scene, g_scene) != 0) {
        void *(*object_new)(void *) = (void *(*)(void *))H->il2cpp_symbol("il2cpp_object_new");
        bool threw = false;
        g_pack_go = object_new(g_go_class);
        void *ctor_args[] = {H->new_string("FastTravelPack")};
        H->invoke(m_go_ctor, g_pack_go, ctor_args, &threw);
        void *add_args[] = {g_container_type};
        g_pack = threw ? NULL : H->invoke(m_go_add_component, g_pack_go, add_args, &threw);
        if (!g_pack || threw) { g_pack = NULL; H->log("fast-travel: could not make the travel pack"); return false; }
        uint8_t yes = 1;
        H->set_field(g_pack, f_con_no_save, &yes);
        H->set_field(g_pack, f_con_inspected, &yes);
        H->set_field(g_pack, f_con_rolled, &yes);
        // The screen's close handler reads these names and fails on a missing
        // one, which left the Back button dead. Empty means the default sound.
        const char *sounds[] = {"m_OpenAudio", "m_CloseAudio", "m_SearchAudio"};
        for (int i = 0; i < 3; i++) {
            TldField *f = H->find_field(g_container_class, sounds[i]);
            if (f) H->set_field(g_pack, f, H->new_string(""));
        }
        snprintf(g_pack_scene, STR, "%s", g_scene);
    }
    g_pack_plan = *plan;
    snprintf(g_pack_gear, STR, "%s", gear);
    g_credit_kcal = g_credit_water = 0.0f;
    if (!pack_show()) return false;
    H->log("fast-travel: travel pack opened for %s: needs %.0f kcal, %.2f L, %d %s", g_houses[g_selected].name,
           plan->kcal_need, plan->litres_need, cfg_count, gear);
    return true;
}

static void start_trip(void);

// The trip starts only with all of its food, water and cost item packed.
static bool pack_ready(float kcal, float litres, int cost) {
    return kcal + 0.5f >= g_pack_plan.kcal_need && litres + 0.005f >= g_pack_plan.litres_need &&
           (cfg_count <= 0 || cost >= cfg_count);
}

// Runs every frame. Returns true while the pack screen is in use.
static bool pack_update(void) {
    if (!g_pack_open) return false;
    if (!call_bool(m_panel_is_enabled, g_pack_panel, NULL)) {
        // Moving water or part of a stack hands over to a "how much" prompt,
        // which hides this screen for a moment. That is not a cancel.
        TldObject *prompts[] = {g_pick_water_type, g_pick_units_type};
        for (int i = 0; i < 2; i++) {
            if (!prompts[i]) continue;
            void *find_args[] = {prompts[i]};
            if (H->invoke(m_find_object, NULL, find_args, NULL)) { g_pack_away_since = 0.0; return true; }
        }
        // Give the screen a moment to come back before calling it closed.
        double away = now_seconds();
        if (g_pack_away_since == 0.0) g_pack_away_since = away;
        if (away - g_pack_away_since < 0.5) return true;
        g_pack_away_since = 0.0;
        // Closed without pressing go: the trip is off, hand everything back.
        pack_settle(false);
        g_pack_open = false;
        hud("Trip cancelled");
        H->log("fast-travel: travel pack closed, trip cancelled");
        return false;
    }
    g_pack_away_since = 0.0;
    static double last_count;
    static char shown[240];
    double now = now_seconds();
    float kcal = 0.0f, litres = 0.0f;
    int cost = 0;
    bool go = H->key_down(cfg_key_pack_go);
    if (go || now - last_count > 0.3) {
        last_count = now;
        pack_tally(&kcal, &litres, &cost);
        char title[240], item[100] = "";
        if (cfg_count > 0) snprintf(item, sizeof item, "%s %d/%d  ", gear_label(g_pack_gear), cost, cfg_count);
        bool ready = pack_ready(kcal, litres, cost);
        // One line: a second line runs into the pack's name above it.
        snprintf(title, sizeof title, "PACK: FOOD %.0f/%.0f  WATER %.2f/%.2f L  %s", kcal, g_pack_plan.kcal_need, litres,
                 g_pack_plan.litres_need, item);
        if (ready) {
            size_t used = strlen(title);
            snprintf(title + used, sizeof title - used, "%s = GO", key_label(cfg_key_pack_go));
        }
        if (strcmp(title, shown) != 0) {
            snprintf(shown, sizeof shown, "%s", title);
            H->log("fast-travel: pack tally: %s", title);
        }
        pack_title(title);
    } else if (*g_pack_line) {
        pack_title(g_pack_line);
    }
    if (!go) return true;
    if (!pack_ready(kcal, litres, cost)) {
        // Say what is still missing; the trip does not start without all of it.
        char msg[200] = "STILL NEED:";
        size_t used = strlen(msg);
        if (kcal + 0.5f < g_pack_plan.kcal_need)
            used += snprintf(msg + used, sizeof msg - used, " %.0f KCAL FOOD", g_pack_plan.kcal_need - kcal);
        if (litres + 0.005f < g_pack_plan.litres_need)
            used += snprintf(msg + used, sizeof msg - used, " %.2f L WATER", g_pack_plan.litres_need - litres);
        if (cfg_count > 0 && cost < cfg_count)
            snprintf(msg + used, sizeof msg - used, " %d %s", cfg_count - cost, gear_label(g_pack_gear));
        pack_title(msg);
        shown[0] = 0;
        last_count = now + 2.5; // leave the message up for a moment
        H->log("fast-travel: go refused: %.0f/%.0f kcal, %.2f/%.2f L, %d/%d item", kcal, g_pack_plan.kcal_need, litres,
               g_pack_plan.litres_need, cost, cfg_count);
        return true;
    }
    pack_settle(true);
    H->log("fast-travel: packed %.0f kcal and %.2f L; covers %.0f of %.0f kcal and %.0f%% of the water", kcal, litres,
           g_credit_kcal, g_pack_plan.kcal_need, g_credit_water * 100.0f);
    H->invoke(m_panel_done, g_pack_panel, NULL, NULL);
    g_pack_open = false;
    shown[0] = 0;
    start_trip();
    return true;
}

static void pack_setup(const char *game) {
    TldClass *container = H->find_class(game, "", "Container"), *panel = H->find_class(game, "", "Panel_Container");
    TldClass *gear = H->find_class(game, "", "GearItem"), *food = H->find_class(game, "", "FoodItem");
    TldClass *water = H->find_class(game, "", "WaterSupply"), *stack = H->find_class(game, "", "StackableItem");
    TldClass *radial = H->find_class(game, "", "Panel_ActionsRadial");
    g_go_class = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "GameObject");
    if (!container || !panel || !g_go_class || !gear || !food || !water || !stack || !radial) return;
    // Any List<GearItem> field gives the list class to make our own from.
    TldField *any_list = H->find_field(radial, "m_TempGearItemListNormal");
    void *(*field_type)(void *) = H->il2cpp_symbol("il2cpp_field_get_type");
    void *(*class_from_type)(void *) = H->il2cpp_symbol("il2cpp_class_from_type");
    if (any_list && field_type && class_from_type) g_gear_list_class = class_from_type(field_type(any_list));
    if (g_gear_list_class) m_list_ctor = H->find_method(g_gear_list_class, ".ctor", 0);
    g_container_class = container;
    TldClass *pick_water = H->find_class(game, "", "Panel_PickWater"), *pick_units = H->find_class(game, "", "Panel_PickUnits");
    if (pick_water) g_pick_water_type = H->type_object(pick_water);
    if (pick_units) g_pick_units_type = H->type_object(pick_units);
    f_panel_capacity_label = H->find_field(panel, "m_Label_ContainerCapacity");
    g_container_type = H->type_object(container);
    g_container_panel_type = H->type_object(panel);
    m_go_ctor = H->find_method_sig(g_go_class, ".ctor", "System.String");
    m_go_add_component = H->find_method_sig(g_go_class, "AddComponent", "System.Type");
    m_panel_set_container = H->find_method(panel, "SetContainer", 2);
    m_panel_enable3 = H->find_method(panel, "Enable", 3);
    m_panel_is_enabled = H->find_method(panel, "IsEnabled", 0);
    m_panel_take_all = H->find_method(panel, "OnMoveAllToInventory", 0);
    m_panel_done = H->find_method(panel, "OnDone", 0);
    m_container_is_empty = H->find_method(container, "IsEmpty", 0);
    m_container_num_gear = H->find_method(container, "GetNumGearWithName", 1);
    m_container_get_items = H->find_method(container, "GetItems", 1);
    m_container_destroy_gear = H->find_method(container, "DestroyGear", 1);
    m_container_remove_gear = H->find_method(container, "RemoveGear", 2);
    TldClass *pm_class = H->find_class(game, "", "PlayerManager"), *inv_class = H->find_class(game, "", "Inventory");
    if (pm_class) m_pm_add_item = H->find_method(pm_class, "AddItemToPlayerInventory", 3);
    if (inv_class) m_inv_add_water = H->find_method(inv_class, "AddToWaterSupply", 2);
    m_water_quality = H->find_method(water, "get_m_WaterQuality", 0);
    f_con_no_save = H->find_field(container, "m_DisableSerialization");
    f_con_inspected = H->find_field(container, "m_Inspected");
    f_con_rolled = H->find_field(container, "m_RolledSpawnChance");
    f_con_capacity = H->find_field(container, "m_Capacity");
    f_panel_nameplate = H->find_field(panel, "m_NameplateLabel");
    f_gear_food = H->find_field(gear, "m_FoodItem");
    f_gear_water = H->find_field(gear, "m_WaterSupply");
    f_gear_stack = H->find_field(gear, "m_StackableItem");
    f_food_calories = H->find_field(food, "m_CaloriesRemaining");
    f_water_volume = H->find_field(water, "m_VolumeInLiters");
    f_stack_units = H->find_field(stack, "m_Units");
    g_pack_ok = g_gear_list_class && m_list_ctor && g_container_type && g_container_panel_type && m_go_ctor &&
                m_go_add_component && m_panel_set_container && m_panel_enable3 && m_panel_is_enabled &&
                m_panel_take_all && m_panel_done && m_container_is_empty && m_container_num_gear &&
                m_container_get_items && m_container_destroy_gear && f_con_no_save && f_con_inspected &&
                f_con_rolled && f_con_capacity && f_panel_nameplate && f_gear_food && f_gear_water && f_gear_stack &&
                f_food_calories && f_water_volume && m_find_object_inactive && m_label_set_text &&
                m_container_remove_gear && m_pm_add_item && m_inv_add_water && m_water_quality;
    H->log("fast-travel: travel pack %s%s", g_pack_ok ? "ready" : "unavailable, trips go without it",
           f_stack_units ? "" : " (stack sizes unknown)");
}

static void menu_setup(const char *game) {
    TldClass *radial = H->find_class(game, "", "Panel_ActionsRadial"), *map = H->find_class(game, "", "Panel_Map");
    TldClass *arm = H->find_class(game, "", "RadialMenuArm"), *icon = H->find_class(game, "", "MapIcon");
    TldClass *label = H->find_class(NULL, "", "UILabel");
    if (!radial || !map || !arm || !icon || !label) { H->log("fast-travel: menu classes missing, keys only"); return; }
    g_radial_type = H->type_object(radial);
    g_map_type = H->type_object(map);
    g_map_type_for_icons = g_map_type;
    m_map_add_load_scene = H->find_method(map, "AddLoadScene", 3);
    m_map_world_to_map = H->find_method(map, "WorldPositionToMapPosition", 2);
    m_map_name_of_scene = H->find_method(map, "GetMapNameOfScene", 1);
    m_world_to_map = m_map_world_to_map;
    TldClass *ui_manager = H->find_class(game, "", "InterfaceManager");
    if (ui_manager) m_loc_id_for_scene = H->find_method_sig(ui_manager, "GetLocIDForScene", "System.String");
    TldClass *transform_class = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Transform");
    if (transform_class) m_get_local_position = H->find_method(transform_class, "get_localPosition", 0);
    H->log("fast-travel: map icons %s", m_find_object_inactive && m_map_add_load_scene ? "available" : "unavailable");
    f_rad_arms = H->find_field(radial, "m_RadialArms");
    f_rad_map_info = H->find_field(radial, "m_OpenMapRadialInfo");
    f_arm_info = H->find_field(arm, "m_RadialInfo");
    f_arm_callback = H->find_field(arm, "m_Callback");
    f_arm_hovered = H->find_field(arm, "m_IsHoveredOver");
    f_arm_hover_name = H->find_field(arm, "m_NameWhenHoveredOver");
    f_arm_center = H->find_field(arm, "m_IsCenterButton");
    f_map_hover_icon = H->find_field(map, "m_MapIconBeingHovered");
    f_map_header = H->find_field(map, "m_HeaderLabel");
    f_icon_loc_id = H->find_field(icon, "m_LocationNameLocID");
    m_rad_enabled = H->find_method(radial, "IsEnabled", 0);
    m_rad_add = H->find_method(radial, "AddRadialSelection", 4);
    m_rad_delegate = H->find_method(radial, "GetDelegateForRadial", 1);
    void *(*nested)(void *, void **) = (void *(*)(void *, void **))H->il2cpp_symbol("il2cpp_class_get_nested_types");
    const char *(*nested_name)(void *) = (const char *(*)(void *))H->il2cpp_symbol("il2cpp_class_get_name");
    if (nested && nested_name) {
        void *it = NULL, *k;
        while ((k = nested(radial, &it))) {
            if (strcmp(nested_name(k), "RadialType")) continue;
            TldField *journal = H->find_field((TldClass *)k, "Journal");
            int32_t value = -1;
            if (journal) H->get_static(journal, &value);
            g_radial_journal = value;
        }
    }
    H->log("fast-travel: the menu's journal action is %s (number %d)", m_rad_delegate && g_radial_journal >= 0 ? "available" : "unavailable, the entry opens the map first", g_radial_journal);
    m_arm_is_empty = H->find_method(arm, "IsEmpty", 0);
    m_map_enabled = H->find_method(map, "IsEnabled", 0);
    m_map_cancel = H->find_method(map, "OnCancel", 0);
    m_label_set_text = H->find_method(label, "set_text", 1);
    g_menu_ok = g_radial_type && g_map_type && f_rad_arms && f_rad_map_info && f_arm_info && f_arm_callback &&
                f_arm_hovered && f_arm_hover_name && f_arm_center && f_map_hover_icon && f_map_header &&
                f_icon_loc_id && m_rad_enabled && m_rad_add && m_arm_is_empty && m_map_enabled && m_map_cancel &&
                m_label_set_text;
    H->log("fast-travel: space bar menu and map picker %s", g_menu_ok ? "ready" : "unavailable (something missing), keys only");
}

#define NEED(var, expr)                                                        \
    do {                                                                       \
        var = (expr);                                                          \
        if (!var) { H->log("fast-travel: missing " #var); missing++; }         \
    } while (0)

int tld_addon_load(const TldHost *host) {
    H = host;
    if (H->api_version != TLD_HOST_API_VERSION) return 2;

    const char *game = "Assembly-CSharp.dll";
    TldClass *gm = H->find_class(game, "", "GameManager");
    g_gm_class = gm;
    TldClass *pm = H->find_class(game, "", "PlayerManager");
    TldClass *tod = H->find_class(game, "", "TimeOfDay");
    TldClass *hudmsg = H->find_class(game, "", "HUDMessage");
    TldClass *td = H->find_class(game, "", "SceneTransitionData");
    TldClass *hunger = H->find_class(game, "", "Hunger");
    TldClass *thirst = H->find_class(game, "", "Thirst");
    TldClass *inv = H->find_class(game, "", "Inventory");
    TldClass *bed = H->find_class(game, "", "Bed");
    TldClass *saves = H->find_class(game, "", "SaveGameSystem");
    TldClass *uobject = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Object");
    TldClass *component = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Component");
    TldClass *transform = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Transform");
    TldClass *door = H->find_class(game, "", "LoadScene");
    if (!gm || !pm || !tod || !hudmsg || !td || !hunger || !thirst || !inv || !bed || !saves || !uobject || !component || !transform || !door) {
        H->log("fast-travel: a required class is missing (game update?)");
        return 1;
    }

    int missing = 0;
    NEED(m_is_main_menu, H->find_method(gm, "IsMainMenuActive", 0));
    NEED(m_get_player_manager, H->find_method(gm, "GetPlayerManagerComponent", 0));
    NEED(m_get_player_transform, H->find_method(gm, "GetPlayerTransform", 0));
    NEED(m_get_time_of_day, H->find_method(gm, "GetTimeOfDayComponent", 0));
    NEED(m_get_hunger, H->find_method(gm, "GetHungerComponent", 0));
    NEED(m_get_thirst, H->find_method(gm, "GetThirstComponent", 0));
    NEED(m_get_inventory, H->find_method(gm, "GetInventoryComponent", 0));
    NEED(m_is_outdoors, H->find_method_sig(gm, "IsOutDoorsScene", "System.String"));
    NEED(m_load_scene, H->find_method_sig(gm, "LoadScene", "System.String,System.String"));
    NEED(f_active_scene, H->find_field(gm, "m_ActiveScene"));
    NEED(f_transition, H->find_field(gm, "m_SceneTransitionData"));
    NEED(f_save_name, H->find_field(saves, "m_CurrentSaveName"));
    NEED(m_player_dead, H->find_method(pm, "PlayerIsDead", 0));
    NEED(m_accelerate, H->find_method_sig(tod, "Accelerate", "System.Single,System.Single,System.Boolean"));
    NEED(m_add_message, H->find_method_sig(hudmsg, "AddMessage", "System.String,System.Boolean,System.Boolean"));
    NEED(m_num_gear, H->find_method_sig(inv, "GetNumGearWithName", "System.String"));
    NEED(m_remove_gear, H->find_method_sig(inv, "RemoveGearFromInventory", "System.String,System.Int32,System.Boolean"));
    NEED(f_td_teleport, H->find_field(td, "m_TeleportPlayerSaveGamePosition"));
    NEED(f_td_spawn, H->find_field(td, "m_SpawnPointName"));
    NEED(f_td_trigger, H->find_field(td, "m_ForceNextSceneLoadTriggerScene"));
    NEED(f_td_pos, H->find_field(td, "m_PosBeforeInteriorLoad"));
    NEED(f_td_current, H->find_field(td, "m_SceneSaveFilenameCurrent"));
    NEED(f_td_next, H->find_field(td, "m_SceneSaveFilenameNextLoad"));
    NEED(f_td_loc_id, H->find_field(td, "m_SceneLocationLocIDOverride"));
    NEED(f_td_location, H->find_field(td, "m_Location"));
    NEED(f_td_outdoor, H->find_field(td, "m_LastOutdoorScene"));
    NEED(f_calories, H->find_field(hunger, "m_CurrentReserveCalories"));
    NEED(f_burn_walk, H->find_field(hunger, "m_CalorieBurnPerHourWalking"));
    NEED(f_burn_stand, H->find_field(hunger, "m_CalorieBurnPerHourStanding"));
    NEED(f_thirst, H->find_field(thirst, "m_CurrentThirst"));
    NEED(f_thirst_per_day, H->find_field(thirst, "m_ThirstIncreasePerDay"));
    NEED(f_thirst_per_liter, H->find_field(thirst, "m_ThirstQuenchedPerLiter"));
    NEED(f_thirst_dehydrated, H->find_field(thirst, "m_DehydratedThreshold"));
    NEED(g_bed_type, H->type_object(bed));
    NEED(f_door_list, H->find_field(door, "m_LoadScenesList"));
    NEED(f_door_scene, H->find_field(door, "m_SceneToLoad"));
    NEED(f_door_exit, H->find_field(door, "m_ExitPointName"));
    NEED(f_door_explored, H->find_field(door, "m_Explored"));
    NEED(f_door_instanced, H->find_field(door, "m_SceneCanBeInstanced"));
    NEED(m_get_transform, H->find_method(component, "get_transform", 0));
    NEED(m_get_position, H->find_method(transform, "get_position", 0));
    NEED(m_get_name, H->find_method(uobject, "get_name", 0));
    NEED(f_inv_items, H->find_field(inv, "m_Items"));
    f_hud_queue = H->find_field(hudmsg, "m_HUDMessageQueue");
    f_hud_elapsed = H->find_field(hudmsg, "m_MessageLabelElapsedDisplayTimeSeconds");
    NEED(object_get_class, (void *(*)(void *))H->il2cpp_symbol("il2cpp_object_get_class"));

    m_find_object = H->find_method_sig(uobject, "FindAnyObjectByType", "System.Type");
    if (!m_find_object) m_find_object = H->find_method_sig(uobject, "FindObjectOfType", "System.Type");
    if (!m_find_object) { H->log("fast-travel: missing m_find_object"); missing++; }
    m_find_object_inactive = H->find_method_sig(uobject, "FindAnyObjectByType", "System.Type,UnityEngine.FindObjectsInactive");
    if (missing) return 1;

    // Optional: readable names for safe houses.
    TldClass *loc = H->find_class(game, "", "Localization");
    if (loc) m_localize = H->find_method_sig(loc, "Get", "System.String");

    TldClass *ui = H->find_class(game, "", "InterfaceManager");
    if (ui) m_scene_display_name = H->find_method_sig(ui, "GetNameForScene", "System.String");
    m_is_loading = ui ? H->find_method(ui, "IsPanelLoadingEnabledOrLoading", 0) : NULL;
    if (!m_is_loading) { H->log("fast-travel: missing m_is_loading"); return 1; }
    m_restore_in_progress = H->find_method(saves, "IsSceneRestoreInProgress", 0);
    NEED(m_time_lapse_active, H->find_method(tod, "IsTimeLapseActive", 0));
    NEED(m_day_number, H->find_method(tod, "GetDayNumber", 0));
    NEED(m_hour, H->find_method(tod, "GetHour", 0));
    NEED(m_minutes, H->find_method(tod, "GetMinutes", 0));
    NEED(m_accelerate_time, H->find_method_sig(tod, "AccelerateTime", "System.Single,System.Single"));
    NEED(m_get_day_scale, H->find_method(tod, "GetDayLengthScale", 0));
    NEED(m_set_day_scale, H->find_method_sig(tod, "SetDayLengthScale", "System.Single"));
    TldClass *game_object = H->find_class("UnityEngine.CoreModule.dll", "UnityEngine", "GameObject");
    NEED(m_get_game_object, H->find_method(component, "get_gameObject", 0));
    NEED(m_active_in_hierarchy, game_object ? H->find_method(game_object, "get_activeInHierarchy", 0) : NULL);
    if (missing) return 1;
    m_add_message_timed = H->find_method_sig(hudmsg, "AddMessage", "System.String,System.Single,System.Boolean,System.Boolean");
    TldClass *panel_hud = H->find_class(game, "", "Panel_HUD");
    if (panel_hud) {
        m_warning = H->find_method_sig(panel_hud, "DisplayWarningMessage", "System.String");
        m_clear_warning = H->find_method(panel_hud, "ClearWarningMessage", 0);
        g_hud_type = H->type_object(panel_hud);
        m_location_reveal = H->find_method_sig(panel_hud, "ShowLocationReveal", "System.String,System.String,System.Boolean");
    }
    if (missing) return 1;

    load_config();
    menu_setup(game);
    pack_setup(game);
    journal_setup(game);
    H->log("fast-travel: ready. Cost %d %s per trip, %.0f m per game hour%s", cfg_count, cfg_item,
           cfg_metres_per_hour, cfg_test_mode ? ", TEST MODE" : "");
    return 0;
}

// A rebuilt copy of the addon is about to take over. Anything in the travel
// pack goes back first: the new copy does not know about this pack, and the
// pack is never saved.
// Keeps the bed note of the place the player is in up to date, both ways: a
// bed or bedroll put down makes it a place to travel to, and taking the last
// one away stops that.
static void bed_watch(double now) {
    static double last;
    if (now - last < 3.0 || g_here < 0 || !g_scene_done || scene_loading()) return;
    last = now;
    int has = scene_has_bed();
    if (g_houses[g_here].bed == has) return;
    g_houses[g_here].bed = has;
    save_houses();
    H->log("fast-travel: %s now has %s", g_houses[g_here].name, has ? "a bed or bedroll" : "no bed or bedroll");
}

void tld_addon_unload(void) {
    if (!H) return;
    page_button_unmute();
    if (g_pack_open && g_pack && g_pack_panel) {
        pack_settle(false);
        if (call_bool(m_panel_is_enabled, g_pack_panel, NULL)) H->invoke(m_panel_done, g_pack_panel, NULL, NULL);
        g_pack_open = false;
    }
    // A trip that is passing time carries on in the rebuilt copy: without
    // this the hours and the packed supplies would be spent and the player
    // left where they started.
    if (g_trip.phase == TRIP_PASSING_TIME && g_trip.dest >= 0 && g_trip.dest < g_count) {
        char path[1200];
        snprintf(path, sizeof path, "%s/addons/fast-travel-pending-trip.tsv", H->host_dir());
        FILE *f = fopen(path, "w");
        if (f) {
            fprintf(f, "%s\t%s\t%.4f\t%.4f\t%.6f\t%.2f\t%.4f\t%s\n", g_save, g_houses[g_trip.dest].key, g_trip.hours, g_trip.start_clock,
                    g_trip.day_scale, g_credit_kcal, g_credit_water, dash(g_trip.gear));
            fclose(f);
            H->log("fast-travel: trip to %s handed to the rebuilt copy", g_houses[g_trip.dest].key);
        }
    }
    H->log("fast-travel: handing over to a rebuilt copy");
}

// Picks up a trip that was passing time when the addon was rebuilt.
static void resume_trip(void) {
    char path[1200], line[800], save[STR] = "", key[STR] = "", gear[STR] = "";
    float hours = 0, start = 0, scale = 0, kcal = 0, water = 0;
    snprintf(path, sizeof path, "%s/addons/fast-travel-pending-trip.tsv", H->host_dir());
    struct stat st;
    FILE *f = fopen(path, "r");
    if (!f) return;
    bool fresh = stat(path, &st) == 0 && time(NULL) - st.st_mtime < 60;
    bool ok = fgets(line, sizeof line, f) && sscanf(line, "%127[^\t]\t%127[^\t]\t%f\t%f\t%f\t%f\t%f\t%127s", save, key, &hours, &start, &scale, &kcal, &water, gear) == 8;
    fclose(f);
    unlink(path);
    if (!ok || !fresh || strcmp(save, g_save) != 0) { H->log("fast-travel: an unfinished trip was found but is too old or for another save; dropped"); return; }
    int dest = -1;
    for (int i = 0; i < g_count; i++)
        if (strcmp(g_houses[i].key, key) == 0) dest = i;
    if (dest < 0) { H->log("fast-travel: unfinished trip to %s dropped, place unknown", key); return; }
    undash(gear);
    g_trip.phase = TRIP_PASSING_TIME;
    g_trip.dest = g_selected = dest;
    g_trip.hours = hours;
    g_trip.start_clock = start;
    g_trip.day_scale = scale;
    g_trip.phase_started = now_seconds();
    g_trip.stable = 0;
    g_trip.saw_loading = false;
    snprintf(g_trip.gear, STR, "%s", gear);
    g_credit_kcal = kcal;
    g_credit_water = water;
    H->log("fast-travel: carrying on with the trip to %s", key);
}

// After the game's own updates, so the reworded captions are what is drawn.
void tld_addon_late_update(void) {
    if (!H || !g_journal_ok) return;
    journal_adopt();
    journal_late();
    page_apply_text();
}

void tld_addon_update(void) {
    double now = now_seconds();
    bool poll = now - g_last_poll >= POLL_SECONDS;
    if (poll) g_last_poll = now;

    if (g_trip.phase != TRIP_NONE) {
        if (poll) trip_update();
        return;
    }
    if (poll) { poll_scene(); outdoor_watch(); }
    bed_watch(now);
    if (pack_update()) return;
    if (menu_update(now)) return;

    bool next = H->key_down(cfg_key_next), go = H->key_down(cfg_key_go);
    if (!next && !go) return;
    if (!in_game()) return;
    H->log("fast-travel: %s key pressed", next ? "pick" : "go");
    if (next) select_next();
    else request_trip();
}
