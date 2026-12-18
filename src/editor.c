#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <SDL.h>
#include <SDL_ttf.h>
#include "launcher.h"
#include <launcher_config.h>
#include "editor.h"
#include "image.h"
#include "util.h"
#include "debug.h"
#include "platform/platform.h"

#define FILENAME_FALLBACK_ICON "application.svg"
#define MAX_CONFIG_LINE 199 // inih's default line buffer is 200 bytes
#define STATUS_DURATION 4000
#define REPEAT_DELAY 400
#define REPEAT_INTERVAL 90
#define ROW_FONT_DIVISOR 24
#define HEADER_FONT_DIVISOR 14
#define SMALL_FONT_DIVISOR 38
#define LIST_WIDTH 0.58F
#define LINE_SPACING 1.6F

typedef enum {
    SCREEN_MENUS,
    SCREEN_ENTRIES,
    SCREEN_APPS,
    SCREEN_CONFIRM,
    NUM_SCREENS
} Screen;

typedef enum {
    ACTION_NONE,
    ACTION_UP,
    ACTION_DOWN,
    ACTION_PAGE_UP,
    ACTION_PAGE_DOWN,
    ACTION_HOME,
    ACTION_END,
    ACTION_SELECT,
    ACTION_BACK,
    ACTION_REMOVE,
    ACTION_SAVE
} Action;

typedef enum {
    CONFIRM_SAVE,
    CONFIRM_DISCARD,
    CONFIRM_CANCEL,
    NUM_CONFIRM_OPTIONS
} ConfirmOption;

// Working copy of a menu entry
typedef struct {
    char *title;
    char *icon_path;
    char *cmd;
} EditEntry;

// Working copy of a menu
typedef struct {
    Menu      *menu;
    EditEntry *entries;
    size_t    num_entries;
    size_t    capacity;
    bool      modified;
} EditMenu;

typedef struct {
    SDL_Texture *texture;
    int w;
    int h;
} Text;

// Gamepad inputs used by the editor, independent from the user's [Gamepad] mapping
static const struct {
    ControlType type;
    int index;
    Action action;
    bool repeat;
} gamepad_inputs[] = {
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_DPAD_UP,       ACTION_UP,        true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_DPAD_DOWN,     ACTION_DOWN,      true},
    {TYPE_AXIS_NEG, SDL_CONTROLLER_AXIS_LEFTY,           ACTION_UP,        true},
    {TYPE_AXIS_POS, SDL_CONTROLLER_AXIS_LEFTY,           ACTION_DOWN,      true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_DPAD_LEFT,     ACTION_PAGE_UP,   true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_DPAD_RIGHT,    ACTION_PAGE_DOWN, true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_LEFTSHOULDER,  ACTION_PAGE_UP,   true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, ACTION_PAGE_DOWN, true},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_A,             ACTION_SELECT,    false},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_B,             ACTION_BACK,      false},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_X,             ACTION_REMOVE,    false},
    {TYPE_BUTTON,   SDL_CONTROLLER_BUTTON_START,         ACTION_SAVE,      false},
};
#define NUM_GAMEPAD_INPUTS (sizeof(gamepad_inputs) / sizeof(gamepad_inputs[0]))

static const SDL_Color color_text      = {0xFF, 0xFF, 0xFF, 0xFF};
static const SDL_Color color_dim       = {0xA8, 0xA8, 0xB0, 0xFF};
static const SDL_Color color_status    = {0xFF, 0xD2, 0x50, 0xFF};
static const SDL_Color color_backdrop  = {0x0C, 0x0C, 0x12, 0xE0};
static const SDL_Color color_selection = {0xFF, 0xFF, 0xFF, 0x38};
static const SDL_Color color_moving    = {0x46, 0x82, 0xDC, 0xC8};
static const SDL_Color color_scrollbar = {0xFF, 0xFF, 0xFF, 0x50};

extern Config config;
extern Geometry geo;
extern SDL_Renderer *renderer;
extern Gamepad *gamepads;
extern Ticks ticks;

static struct {
    bool active;
    Screen screen;
    EditMenu *menus;
    size_t num_menus;
    size_t menu_index;
    AppInfo *apps;
    size_t num_apps;
    bool apps_scanned;
    char *fallback_icon;
    int selection[NUM_SCREENS];
    int scroll[NUM_SCREENS];
    bool moving;
    bool backed_up;
    bool dirty;
    char status[256];
    Uint32 status_time;
    SDL_Keycode last_key;

    // Rendering
    TTF_Font *font;
    TTF_Font *font_header;
    TTF_Font *font_small;
    int row_height;
    int visible_rows;
    Text header;
    Text counter;
    Text hints;
    Text status_text;
    Text preview_title;
    Text preview_cmd;
    Text *row_left;
    Text *row_right;
    int num_row_textures;
    SDL_Texture *preview_icon;
    char *preview_icon_path;

    // Gamepad input state
    bool held[NUM_GAMEPAD_INPUTS];
    Uint32 pressed_time[NUM_GAMEPAD_INPUTS];
    Uint32 repeat_time[NUM_GAMEPAD_INPUTS];
} ed;

static void close_editor(bool menus_changed);

// A function to show a message at the bottom of the screen
static void set_status(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(ed.status, sizeof(ed.status), format, args);
    va_end(args);
    ed.status_time = SDL_GetTicks();
    ed.dirty = true;
}

static bool any_menu_modified()
{
    for (size_t i = 0; i < ed.num_menus; i++) {
        if (ed.menus[i].modified)
            return true;
    }
    return false;
}

// A function to add an entry to the end of a working copy menu
static void add_edit_entry(EditMenu *menu, const char *title, const char *icon_path, const char *cmd)
{
    if (menu->num_entries == menu->capacity) {
        menu->capacity = menu->capacity ? menu->capacity * 2 : 16;
        menu->entries = realloc(menu->entries, menu->capacity * sizeof(EditEntry));
    }
    menu->entries[menu->num_entries++] = (EditEntry) {
        .title = strdup(title),
        .icon_path = strdup(icon_path),
        .cmd = strdup(cmd)
    };
}

static void free_edit_entry(EditEntry *entry)
{
    free(entry->title);
    free(entry->icon_path);
    free(entry->cmd);
}

// Number of rows in the list of the current screen
static int num_rows()
{
    switch (ed.screen) {
        case SCREEN_MENUS:
            return (int) ed.num_menus + 2; // + "Save and exit", "Exit without saving"
        case SCREEN_ENTRIES:
            return (int) ed.menus[ed.menu_index].num_entries + 1; // + "Add application"
        case SCREEN_APPS:
            return ed.num_apps ? (int) ed.num_apps : 1;
        case SCREEN_CONFIRM:
            return NUM_CONFIRM_OPTIONS;
        default:
            return 0;
    }
}

static bool app_in_menu(const AppInfo *app, const EditMenu *menu)
{
    for (size_t i = 0; i < menu->num_entries; i++) {
        if (!strcmp(menu->entries[i].cmd, app->cmd))
            return true;
    }
    return false;
}

// Text of a row in the list: left column and (dimmed) right column
static void get_row_text(int row, const char **left, char *right, size_t right_size)
{
    EditMenu *menu = &ed.menus[ed.menu_index];
    *left = "";
    right[0] = '\0';
    switch (ed.screen) {
        case SCREEN_MENUS:
            if (row < (int) ed.num_menus) {
                *left = ed.menus[row].menu->name;
                snprintf(right, right_size, "%s%zu %s",
                    ed.menus[row].modified ? "modified  " : "",
                    ed.menus[row].num_entries,
                    ed.menus[row].num_entries == 1 ? "entry" : "entries"
                );
            }
            else if (row == (int) ed.num_menus)
                *left = "Save and exit";
            else
                *left = any_menu_modified() ? "Exit without saving" : "Exit";
            break;

        case SCREEN_ENTRIES:
            if (row < (int) menu->num_entries) {
                const char *cmd = menu->entries[row].cmd;
                const char *base = strrchr(cmd, PATH_SEPARATOR[0]);
                *left = menu->entries[row].title;
                copy_string(right, cmd[0] == ':' || base == NULL ? cmd : base + 1, right_size);
            }
            else
                *left = "+ Add application";
            break;

        case SCREEN_APPS:
            if (ed.num_apps == 0)
                *left = "No applications found";
            else {
                *left = ed.apps[row].name;
                if (app_in_menu(&ed.apps[row], menu))
                    copy_string(right, "in menu", right_size);
            }
            break;

        case SCREEN_CONFIRM:
            *left = row == CONFIRM_SAVE ? "Save changes" : row == CONFIRM_DISCARD ? "Discard changes" : "Keep editing";
            break;

        default:
            break;
    }
}

// A function to copy the menus from the config into a working copy
static void load_working_copy()
{
    ed.num_menus = config.num_menus;
    ed.menus = calloc(ed.num_menus, sizeof(EditMenu));
    Menu *menu = config.first_menu;
    for (size_t i = 0; i < ed.num_menus && menu != NULL; i++, menu = menu->next) {
        ed.menus[i].menu = menu;
        for (Entry *entry = menu->first_entry; entry != NULL; entry = entry->next)
            add_edit_entry(&ed.menus[i], entry->title, entry->icon_path, entry->cmd);
    }
}

static void free_working_copy()
{
    for (size_t i = 0; i < ed.num_menus; i++) {
        for (size_t j = 0; j < ed.menus[i].num_entries; j++)
            free_edit_entry(&ed.menus[i].entries[j]);
        free(ed.menus[i].entries);
    }
    free(ed.menus);
    ed.menus = NULL;
    ed.num_menus = 0;
}

// A function to find the generic icon used for applications without an icon
static char *find_fallback_icon()
{
    char exe_buffer[MAX_PATH_CHARS + 1];
    const char *prefixes[2];
    prefixes[0] = join_paths(exe_buffer, sizeof(exe_buffer), 3, config.exe_path, PATH_ASSETS_EXE, "icons");
#ifdef __unix__
    char system_buffer[MAX_PATH_CHARS + 1];
    prefixes[1] = join_paths(system_buffer, sizeof(system_buffer), 2, PATH_ASSETS_SYSTEM, "icons");
#else
    char relative_buffer[MAX_PATH_CHARS + 1];
    prefixes[1] = join_paths(relative_buffer, sizeof(relative_buffer), 2, PATH_ASSETS_RELATIVE, "icons");
#endif
    return find_file(FILENAME_FALLBACK_ICON, 2, prefixes);
}

// A function to read a whole line of any length from a file
static char *read_line(FILE *file)
{
    size_t capacity = 256;
    size_t length = 0;
    char *line = malloc(capacity);
    while (fgets(line + length, (int) (capacity - length), file) != NULL) {
        length += strlen(line + length);
        if (length && line[length - 1] == '\n')
            break;
        capacity *= 2;
        line = realloc(line, capacity);
    }
    if (length == 0 && feof(file)) {
        free(line);
        return NULL;
    }
    while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        line[--length] = '\0';
    return line;
}

static EditMenu *find_edit_menu(const char *name)
{
    for (size_t i = 0; i < ed.num_menus; i++) {
        if (!strcmp(ed.menus[i].menu->name, name))
            return &ed.menus[i];
    }
    return NULL;
}

// A function to write the config file with the modified menus. Lines of other
// sections, comments and blank lines are kept as they are. In modified menus
// the entry lines are replaced with the new list, written below the section header.
static bool write_config()
{
    // Read the current config file
    FILE *file = fopen(config.config_path, "r");
    if (file == NULL) {
        set_status("Could not read %s", config.config_path);
        return false;
    }
    char **lines = NULL;
    size_t num_lines = 0;
    for (char *line; (line = read_line(file)) != NULL; num_lines++) {
        lines = realloc(lines, (num_lines + 1) * sizeof(char*));
        lines[num_lines] = line;
    }
    fclose(file);

    // Open a temporary file next to the config file. If the config file's
    // directory isn't writable (e.g. the system-wide config), save to the
    // user's config directory instead, which takes priority at startup.
    char dest[MAX_PATH_CHARS + 1];
    char tmp[MAX_PATH_CHARS + 8];
    copy_string(dest, config.config_path, sizeof(dest));
    snprintf(tmp, sizeof(tmp), "%s.tmp", dest);
    FILE *out = fopen(tmp, FILE_MODE_WRITE);
#ifdef __unix__
    if (out == NULL && getenv("HOME") != NULL) {
        char dir[MAX_PATH_CHARS + 1];
        join_paths(dir, sizeof(dir), 3, getenv("HOME"), ".config", EXECUTABLE_TITLE);
        join_paths(dest, sizeof(dest), 2, dir, FILENAME_DEFAULT_CONFIG);
        if (strcmp(dest, config.config_path)) {
            make_directory(dir);
            snprintf(tmp, sizeof(tmp), "%s.tmp", dest);
            out = fopen(tmp, FILE_MODE_WRITE);
        }
    }
#endif
    if (out == NULL) {
        set_status("Could not write %s", dest);
        for (size_t i = 0; i < num_lines; i++)
            free(lines[i]);
        free(lines);
        return false;
    }

    // Keep a backup of the original file
    bool same_file = !strcmp(dest, config.config_path);
    if (same_file && !ed.backed_up) {
        char backup[MAX_PATH_CHARS + 8];
        snprintf(backup, sizeof(backup), "%s.bak", dest);
        FILE *bak = fopen(backup, FILE_MODE_WRITE);
        if (bak != NULL) {
            for (size_t i = 0; i < num_lines; i++)
                fprintf(bak, "%s\n", lines[i]);
            fclose(bak);
            ed.backed_up = true;
        }
    }

    // Write the new config
    bool *written = calloc(ed.num_menus, sizeof(bool));
    EditMenu *section_menu = NULL;
    for (size_t i = 0; i < num_lines; i++) {
        const char *p = lines[i];
        while (*p == ' ' || *p == '\t')
            p++;

        // Section header
        if (*p == '[' && strchr(p, ']') != NULL) {
            char name[MAX_PATH_CHARS + 1];
            copy_string(name, p + 1, sizeof(name));
            *strchr(name, ']') = '\0';
            section_menu = find_edit_menu(name);
            if (section_menu != NULL && !section_menu->modified)
                section_menu = NULL;
            fprintf(out, "%s\n", lines[i]);
            if (section_menu != NULL && !written[section_menu - ed.menus]) {
                for (size_t j = 0; j < section_menu->num_entries; j++) {
                    EditEntry *entry = &section_menu->entries[j];
                    fprintf(out, "Entry%zu=%s;%s;%s\n", j + 1, entry->title, entry->icon_path, entry->cmd);
                }
                written[section_menu - ed.menus] = true;
            }
            continue;
        }

        // Skip the old entries of modified menus
        if (section_menu != NULL && *p != '#' && *p != ';' && strchr(p, '=') != NULL)
            continue;
        fprintf(out, "%s\n", lines[i]);
    }
    bool error = ferror(out) != 0;
    error = fclose(out) != 0 || error;
    free(written);
    for (size_t i = 0; i < num_lines; i++)
        free(lines[i]);
    free(lines);

    // Replace the config file
#ifdef _WIN32
    if (!error)
        remove(dest);
#endif
    if (error || rename(tmp, dest) != 0) {
        remove(tmp);
        set_status("Could not write %s", dest);
        return false;
    }
    if (!same_file) {
        log_debug("Config file is not writable, saved to %s", dest);
        free(config.config_path);
        config.config_path = strdup(dest);
    }
    log_debug("Saved menus to %s", dest);
    return true;
}

// A function to free a menu's entries, including their textures
static void free_menu_entries(Menu *menu)
{
    Entry *entry = menu->first_entry;
    while (entry != NULL) {
        Entry *next = entry->next;
        if (menu->rendered) {
            SDL_DestroyTexture(entry->icon);
            SDL_DestroyTexture(entry->icon_selected);
            SDL_DestroyTexture(entry->title_texture);
        }
        free(entry->title);
        free(entry->icon_path);
        free(entry->icon_selected_path);
        free(entry->cmd);
        free(entry);
        entry = next;
    }
    menu->first_entry = NULL;
    menu->num_entries = 0;
}

// A function to replace the launcher's menus with the working copy
static void apply_changes()
{
    for (size_t i = 0; i < ed.num_menus; i++) {
        EditMenu *edit_menu = &ed.menus[i];
        Menu *menu = edit_menu->menu;
        if (!edit_menu->modified)
            continue;

        free_menu_entries(menu);
        Entry *previous = NULL;
        for (size_t j = 0; j < edit_menu->num_entries; j++) {
            Entry *entry = calloc(1, sizeof(Entry));
            entry->title = strdup(edit_menu->entries[j].title);
            entry->icon_path = strdup(edit_menu->entries[j].icon_path);
            entry->icon_selected_path = selected_path(entry->icon_path);
            entry->cmd = strdup(edit_menu->entries[j].cmd);
            entry->previous = previous;
            if (previous == NULL)
                menu->first_entry = entry;
            else
                previous->next = entry;
            previous = entry;
            menu->num_entries++;
        }
        menu->rendered = false;
        menu->root_entry = menu->first_entry;
        menu->last_selected_entry = menu->first_entry;
        menu->page = 0;
        menu->highlight_position = 0;
    }
}

static void save_and_close()
{
    if (!any_menu_modified()) {
        close_editor(false);
        return;
    }
    if (write_config()) {
        apply_changes();
        close_editor(true);
    }
}

// A function to add an application to the menu being edited
static void add_application(const AppInfo *app)
{
    EditMenu *menu = &ed.menus[ed.menu_index];
    const char *icon = app->icon_path != NULL ? app->icon_path : ed.fallback_icon;
    if (icon == NULL) {
        set_status("No icon found for %s", app->name);
        return;
    }

    // Semicolons separate the fields of an entry, and a title that ends
    // with whitespace before one would start an inline comment
    char title[256];
    copy_string(title, app->name, sizeof(title));
    for (char *c = title; *c != '\0'; c++) {
        if (*c == ';')
            *c = ',';
    }
    size_t length = strlen(title);
    while (length && title[length - 1] == ' ')
        title[--length] = '\0';

    // Entry lines that are too long would be cut off when the config is read
    char line[MAX_PATH_CHARS * 3];
    int line_length = snprintf(line, sizeof(line), "Entry%zu=%s;%s;%s", menu->num_entries + 1, title, icon, app->cmd);
    if (line_length > MAX_CONFIG_LINE) {
        set_status("Can't add %s: its paths are too long for the config file", title);
        return;
    }

    add_edit_entry(menu, title, icon, app->cmd);
    menu->modified = true;
    ed.screen = SCREEN_ENTRIES;
    ed.selection[SCREEN_ENTRIES] = (int) menu->num_entries - 1;
    set_status("Added %s", title);
}

static void remove_entry(int row)
{
    EditMenu *menu = &ed.menus[ed.menu_index];
    if (menu->num_entries <= 1) {
        set_status("A menu needs at least one entry");
        return;
    }
    set_status("Removed %s", menu->entries[row].title);
    free_edit_entry(&menu->entries[row]);
    memmove(&menu->entries[row], &menu->entries[row + 1], (menu->num_entries - (size_t) row - 1) * sizeof(EditEntry));
    menu->num_entries--;
    menu->modified = true;
    if (ed.selection[SCREEN_ENTRIES] >= (int) menu->num_entries)
        ed.selection[SCREEN_ENTRIES] = (int) menu->num_entries - 1;
}

static void open_apps_screen()
{
    if (!ed.apps_scanned) {
        ed.apps = scan_applications(&ed.num_apps);
        ed.apps_scanned = true;
        log_debug("Found %zu applications", ed.num_apps);
    }
    ed.screen = SCREEN_APPS;
    ed.selection[SCREEN_APPS] = 0;
    ed.scroll[SCREEN_APPS] = 0;
}

// A function to move the selection (and the grabbed entry, if moving)
static void move_selection(int delta, bool wrap)
{
    int rows = num_rows();
    int *selection = &ed.selection[ed.screen];

    if (ed.moving) {
        EditMenu *menu = &ed.menus[ed.menu_index];
        int target = *selection + delta;
        if (target < 0 || target >= (int) menu->num_entries)
            return;
        EditEntry tmp = menu->entries[*selection];
        menu->entries[*selection] = menu->entries[target];
        menu->entries[target] = tmp;
        menu->modified = true;
        *selection = target;
        return;
    }

    int target = *selection + delta;
    if (wrap)
        target = (target % rows + rows) % rows;
    else if (target < 0)
        target = 0;
    else if (target >= rows)
        target = rows - 1;
    *selection = target;
}

static void handle_action(Action action)
{
    int row = ed.selection[ed.screen];
    EditMenu *menu = &ed.menus[ed.menu_index];
    ticks.last_input = SDL_GetTicks();
    ed.dirty = true;

    switch (action) {
        case ACTION_UP:
            move_selection(-1, true);
            break;
        case ACTION_DOWN:
            move_selection(1, true);
            break;
        case ACTION_PAGE_UP:
            move_selection(-ed.visible_rows, false);
            break;
        case ACTION_PAGE_DOWN:
            move_selection(ed.visible_rows, false);
            break;
        case ACTION_HOME:
            move_selection(-num_rows(), false);
            break;
        case ACTION_END:
            move_selection(num_rows(), false);
            break;

        case ACTION_SELECT:
            if (ed.screen == SCREEN_MENUS) {
                if (row < (int) ed.num_menus) {
                    ed.menu_index = (size_t) row;
                    ed.screen = SCREEN_ENTRIES;
                    ed.selection[SCREEN_ENTRIES] = 0;
                    ed.scroll[SCREEN_ENTRIES] = 0;
                }
                else if (row == (int) ed.num_menus)
                    save_and_close();
                else
                    close_editor(false);
            }
            else if (ed.screen == SCREEN_ENTRIES) {
                if (ed.moving)
                    ed.moving = false;
                else if (row < (int) menu->num_entries)
                    ed.moving = true;
                else
                    open_apps_screen();
            }
            else if (ed.screen == SCREEN_APPS) {
                if (ed.num_apps)
                    add_application(&ed.apps[row]);
            }
            else if (ed.screen == SCREEN_CONFIRM) {
                if (row == CONFIRM_SAVE)
                    save_and_close();
                else if (row == CONFIRM_DISCARD)
                    close_editor(false);
                else
                    ed.screen = SCREEN_MENUS;
            }
            break;

        case ACTION_BACK:
            if (ed.screen == SCREEN_MENUS) {
                if (any_menu_modified()) {
                    ed.screen = SCREEN_CONFIRM;
                    ed.selection[SCREEN_CONFIRM] = CONFIRM_SAVE;
                }
                else
                    close_editor(false);
            }
            else if (ed.screen == SCREEN_ENTRIES) {
                if (ed.moving)
                    ed.moving = false;
                else
                    ed.screen = SCREEN_MENUS;
            }
            else if (ed.screen == SCREEN_APPS)
                ed.screen = SCREEN_ENTRIES;
            else if (ed.screen == SCREEN_CONFIRM)
                ed.screen = SCREEN_MENUS;
            break;

        case ACTION_REMOVE:
            if (ed.screen == SCREEN_ENTRIES && !ed.moving && row < (int) menu->num_entries)
                remove_entry(row);
            break;

        case ACTION_SAVE:
            save_and_close();
            break;

        default:
            break;
    }
}

// A function to check whether a gamepad input is pressed on any connected gamepad
static bool gamepad_input_pressed(size_t i)
{
    for (Gamepad *gamepad = gamepads; gamepad != NULL; gamepad = gamepad->next) {
        if (gamepad->controller == NULL)
            continue;
        if (gamepad_inputs[i].type == TYPE_BUTTON) {
            if (SDL_GameControllerGetButton(gamepad->controller, gamepad_inputs[i].index))
                return true;
        }
        else {
            int value = SDL_GameControllerGetAxis(gamepad->controller, gamepad_inputs[i].index);
            if (gamepad_inputs[i].type == TYPE_AXIS_NEG ? value < -GAMEPAD_DEADZONE : value > GAMEPAD_DEADZONE)
                return true;
        }
    }
    return false;
}

static void free_text(Text *text)
{
    if (text->texture != NULL)
        SDL_DestroyTexture(text->texture);
    *text = (Text) {NULL, 0, 0};
}

// A function to render a line of text, truncated with "..." to fit max_width.
// With truncate_start, the beginning of the text is cut off instead of the end.
static void set_text(Text *text, TTF_Font *font, const char *string, SDL_Color color, int max_width, bool truncate_start)
{
    free_text(text);
    if (string == NULL || string[0] == '\0')
        return;

    char *buffer = malloc(strlen(string) + 4);
    strcpy(buffer, string);
    int w, h;
    TTF_SizeUTF8(font, buffer, &w, &h);
    if (max_width > 0 && w > max_width) {
        size_t length = strlen(string);
        size_t start = 0;
        size_t end = length;
        while (w > max_width && start < end) {
            // Drop one UTF-8 character
            if (truncate_start) {
                do start++; while (start < end && (string[start] & 0xC0) == 0x80);
                snprintf(buffer, length + 4, "...%s", string + start);
            }
            else {
                do end--; while (end > start && (string[end] & 0xC0) == 0x80);
                snprintf(buffer, length + 4, "%.*s...", (int) end, string);
            }
            TTF_SizeUTF8(font, buffer, &w, &h);
        }
    }
    SDL_Surface *surface = TTF_RenderUTF8_Blended(font, buffer, color);
    free(buffer);
    if (surface == NULL)
        return;
    text->w = surface->w;
    text->h = surface->h;
    text->texture = load_texture(surface);
}

static void draw_text(Text *text, int x, int y)
{
    if (text->texture == NULL)
        return;
    SDL_Rect rect = {x, y, text->w, text->h};
    SDL_RenderCopy(renderer, text->texture, NULL, &rect);
}

static void fill_rect(int x, int y, int w, int h, SDL_Color color)
{
    SDL_Rect rect = {x, y, w, h};
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_RenderFillRect(renderer, &rect);
}

static void free_row_textures()
{
    for (int i = 0; i < ed.num_row_textures; i++) {
        free_text(&ed.row_left[i]);
        free_text(&ed.row_right[i]);
    }
}

static void free_textures()
{
    free_row_textures();
    free_text(&ed.header);
    free_text(&ed.counter);
    free_text(&ed.hints);
    free_text(&ed.status_text);
    free_text(&ed.preview_title);
    free_text(&ed.preview_cmd);
    if (ed.preview_icon != NULL)
        SDL_DestroyTexture(ed.preview_icon);
    ed.preview_icon = NULL;
    free(ed.preview_icon_path);
    ed.preview_icon_path = NULL;
}

// A function to update the preview of the selected entry or application
static void update_preview(int panel_width)
{
    const char *title = NULL;
    const char *icon_path = NULL;
    const char *cmd = NULL;
    int row = ed.selection[ed.screen];
    EditMenu *menu = &ed.menus[ed.menu_index];

    if (ed.screen == SCREEN_ENTRIES && row < (int) menu->num_entries) {
        title = menu->entries[row].title;
        icon_path = menu->entries[row].icon_path;
        cmd = menu->entries[row].cmd;
    }
    else if (ed.screen == SCREEN_APPS && ed.num_apps) {
        title = ed.apps[row].name;
        icon_path = ed.apps[row].icon_path != NULL ? ed.apps[row].icon_path : ed.fallback_icon;
        cmd = ed.apps[row].cmd;
    }

    set_text(&ed.preview_title, ed.font, title, color_text, panel_width, false);
    set_text(&ed.preview_cmd, ed.font_small, cmd, color_dim, panel_width, true);

    // Only reload the icon if it changed
    if (icon_path == NULL || ed.preview_icon_path == NULL || strcmp(icon_path, ed.preview_icon_path)) {
        if (ed.preview_icon != NULL)
            SDL_DestroyTexture(ed.preview_icon);
        free(ed.preview_icon_path);
        ed.preview_icon = load_icon_texture(icon_path, MIN(panel_width / 2, geo.screen_height / 3));
        ed.preview_icon_path = icon_path != NULL ? strdup(icon_path) : NULL;
    }
}

// A function to re-render all text after the state changed
static void update_textures(int list_width, int panel_width)
{
    char buffer[MAX_PATH_CHARS + 1];
    int rows = num_rows();
    int *selection = &ed.selection[ed.screen];
    int *scroll = &ed.scroll[ed.screen];
    if (*selection >= rows)
        *selection = rows - 1;

    // Keep the selection visible
    if (*selection < *scroll)
        *scroll = *selection;
    else if (*selection >= *scroll + ed.visible_rows)
        *scroll = *selection - ed.visible_rows + 1;
    if (*scroll > rows - ed.visible_rows)
        *scroll = rows - ed.visible_rows > 0 ? rows - ed.visible_rows : 0;

    // Header
    const char *menu_name = ed.menus[ed.menu_index].menu->name;
    if (ed.screen == SCREEN_MENUS)
        copy_string(buffer, "Settings: Menus", sizeof(buffer));
    else if (ed.screen == SCREEN_ENTRIES)
        snprintf(buffer, sizeof(buffer), "Settings: %s%s", menu_name, ed.moving ? " (moving)" : "");
    else if (ed.screen == SCREEN_APPS)
        snprintf(buffer, sizeof(buffer), "Add to %s", menu_name);
    else
        copy_string(buffer, "Save your changes?", sizeof(buffer));
    set_text(&ed.header, ed.font_header, buffer, color_text, geo.screen_width - 2 * geo.screen_margin, false);
    snprintf(buffer, sizeof(buffer), "%d / %d", *selection + 1, rows);
    set_text(&ed.counter, ed.font_small, buffer, color_dim, 0, false);

    // Hints
    const char *hints = "";
    if (ed.screen == SCREEN_MENUS)
        hints = "A / Enter: Open     B / Back: Exit     Start / S: Save and exit";
    else if (ed.screen == SCREEN_ENTRIES && ed.moving)
        hints = "Up / Down: Move     A / Enter: Drop";
    else if (ed.screen == SCREEN_ENTRIES)
        hints = "A / Enter: Move     X / Del: Remove     B / Back: Back     Start / S: Save and exit";
    else if (ed.screen == SCREEN_APPS)
        hints = "A / Enter: Add     LB / RB: Page     B / Back: Cancel";
    else
        hints = "A / Enter: Choose     B / Back: Back";
    set_text(&ed.hints, ed.font_small, hints, color_dim, geo.screen_width - 2 * geo.screen_margin, false);
    bool show_status = ed.status[0] != '\0' && SDL_GetTicks() - ed.status_time < STATUS_DURATION;
    set_text(&ed.status_text, ed.font_small, show_status ? ed.status : NULL, color_status, list_width, false);

    // Rows
    free_row_textures();
    if (ed.num_row_textures < ed.visible_rows) {
        ed.row_left = realloc(ed.row_left, (size_t) ed.visible_rows * sizeof(Text));
        ed.row_right = realloc(ed.row_right, (size_t) ed.visible_rows * sizeof(Text));
        ed.num_row_textures = ed.visible_rows;
    }
    int padding = ed.row_height / 3;
    for (int i = 0; i < ed.num_row_textures; i++) {
        ed.row_left[i] = (Text) {NULL, 0, 0};
        ed.row_right[i] = (Text) {NULL, 0, 0};
        int row = *scroll + i;
        if (i >= ed.visible_rows || row >= rows)
            continue;
        const char *left;
        get_row_text(row, &left, buffer, sizeof(buffer));
        set_text(&ed.row_right[i], ed.font_small, buffer, color_dim, list_width / 3, true);
        int max_left = list_width - 2 * padding - (ed.row_right[i].w ? ed.row_right[i].w + padding : 0);
        set_text(&ed.row_left[i], ed.font, left, color_text, max_left, false);
    }

    update_preview(panel_width);
    ed.dirty = false;
}

// A function to open the settings screen
bool editor_open()
{
    if (ed.active)
        return true;
    if (config.num_menus == 0)
        return false;

    memset(&ed, 0, sizeof(ed));
    ed.font = TTF_OpenFont(config.title_font_path, geo.screen_height / ROW_FONT_DIVISOR);
    ed.font_header = TTF_OpenFont(config.title_font_path, geo.screen_height / HEADER_FONT_DIVISOR);
    ed.font_small = TTF_OpenFont(config.title_font_path, geo.screen_height / SMALL_FONT_DIVISOR);
    if (ed.font == NULL || ed.font_header == NULL || ed.font_small == NULL) {
        log_error("Could not load font for settings screen\n%s", TTF_GetError());
        if (ed.font != NULL)
            TTF_CloseFont(ed.font);
        if (ed.font_header != NULL)
            TTF_CloseFont(ed.font_header);
        if (ed.font_small != NULL)
            TTF_CloseFont(ed.font_small);
        return false;
    }

    load_working_copy();
    ed.fallback_icon = find_fallback_icon();
    ed.row_height = (int) ((float) TTF_FontHeight(ed.font) * LINE_SPACING);
    int list_top = geo.screen_margin + TTF_FontHeight(ed.font_header) + geo.screen_margin / 2;
    int list_bottom = geo.screen_height - geo.screen_margin - 2 * TTF_FontHeight(ed.font_small) - geo.screen_margin / 2;
    ed.visible_rows = (list_bottom - list_top) / ed.row_height;
    if (ed.visible_rows < 1)
        ed.visible_rows = 1;

    // Buttons that are still held from opening the editor must be released first
    for (size_t i = 0; i < NUM_GAMEPAD_INPUTS; i++)
        ed.held[i] = gamepad_input_pressed(i);

    ed.active = true;
    ed.dirty = true;
    log_debug("Opened settings screen");
    return true;
}

static void close_editor(bool menus_changed)
{
    free_textures();
    free(ed.row_left);
    free(ed.row_right);
    TTF_CloseFont(ed.font);
    TTF_CloseFont(ed.font_header);
    TTF_CloseFont(ed.font_small);
    free_working_copy();
    free_applications(ed.apps, ed.num_apps);
    free(ed.fallback_icon);
    SDL_Keycode key = ed.last_key;
    memset(&ed, 0, sizeof(ed));
    log_debug("Closed settings screen");
    editor_closed(menus_changed, key);
}

bool editor_active()
{
    return ed.active;
}

// A function to handle keyboard input while the settings screen is open
void editor_handle_event(SDL_Event *event)
{
    if (!ed.active || event->type != SDL_KEYDOWN)
        return;

    bool repeat = event->key.repeat != 0;
    Action action = ACTION_NONE;
    switch (event->key.keysym.sym) {
        case SDLK_UP:        action = ACTION_UP;        break;
        case SDLK_DOWN:      action = ACTION_DOWN;      break;
        case SDLK_LEFT:
        case SDLK_PAGEUP:    action = ACTION_PAGE_UP;   break;
        case SDLK_RIGHT:
        case SDLK_PAGEDOWN:  action = ACTION_PAGE_DOWN; break;
        case SDLK_HOME:      action = ACTION_HOME;      break;
        case SDLK_END:       action = ACTION_END;       break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:  action = repeat ? ACTION_NONE : ACTION_SELECT; break;
        case SDLK_BACKSPACE:
        case SDLK_AC_BACK:
        case SDLK_ESCAPE:    action = repeat ? ACTION_NONE : ACTION_BACK;   break;
        case SDLK_DELETE:
        case SDLK_x:         action = repeat ? ACTION_NONE : ACTION_REMOVE; break;
        case SDLK_s:         action = repeat ? ACTION_NONE : ACTION_SAVE;   break;
        default:             break;
    }
    if (action != ACTION_NONE) {
        ed.last_key = event->key.keysym.sym;
        handle_action(action);
    }
}

// A function to poll the gamepads while the settings screen is open
void editor_update()
{
    if (!ed.active)
        return;

    Uint32 now = SDL_GetTicks();
    for (size_t i = 0; i < NUM_GAMEPAD_INPUTS && ed.active; i++) {
        bool pressed = gamepad_input_pressed(i);
        if (!pressed) {
            ed.held[i] = false;
            continue;
        }
        bool fire = false;
        if (!ed.held[i]) {
            ed.held[i] = true;
            ed.pressed_time[i] = now;
            ed.repeat_time[i] = now;
            fire = true;
        }
        else if (gamepad_inputs[i].repeat && now - ed.pressed_time[i] >= REPEAT_DELAY &&
        now - ed.repeat_time[i] >= REPEAT_INTERVAL) {
            ed.repeat_time[i] = now;
            fire = true;
        }
        if (fire) {
            ed.last_key = SDLK_UNKNOWN;
            handle_action(gamepad_inputs[i].action);
        }
    }

    // Hide the status message once it expires
    if (ed.active && ed.status[0] != '\0' && now - ed.status_time >= STATUS_DURATION) {
        ed.status[0] = '\0';
        ed.dirty = true;
    }
}

// A function to draw the settings screen
void editor_render()
{
    if (!ed.active)
        return;

    int margin = geo.screen_margin;
    int list_x = margin;
    int list_y = margin + TTF_FontHeight(ed.font_header) + margin / 2;
    int list_width = (int) ((float) geo.screen_width * LIST_WIDTH);
    int panel_x = list_x + list_width + margin;
    int panel_width = geo.screen_width - panel_x - margin;
    if (ed.dirty)
        update_textures(list_width, panel_width);

    // Backdrop
    fill_rect(0, 0, geo.screen_width, geo.screen_height, color_backdrop);

    // Header
    draw_text(&ed.header, margin, margin);
    draw_text(&ed.counter, list_x + list_width - ed.counter.w, margin + TTF_FontHeight(ed.font_header) - ed.counter.h);

    // List
    int rows = num_rows();
    int scroll = ed.scroll[ed.screen];
    int padding = ed.row_height / 3;
    for (int i = 0; i < ed.visible_rows && scroll + i < rows; i++) {
        int y = list_y + i * ed.row_height;
        if (scroll + i == ed.selection[ed.screen])
            fill_rect(list_x, y, list_width, ed.row_height, ed.moving ? color_moving : color_selection);
        draw_text(&ed.row_left[i], list_x + padding, y + (ed.row_height - ed.row_left[i].h) / 2);
        draw_text(&ed.row_right[i], list_x + list_width - padding - ed.row_right[i].w, y + (ed.row_height - ed.row_right[i].h) / 2);
    }

    // Scrollbar
    if (rows > ed.visible_rows) {
        int track_height = ed.visible_rows * ed.row_height;
        int thumb_height = track_height * ed.visible_rows / rows;
        int thumb_y = list_y + (track_height - thumb_height) * scroll / (rows - ed.visible_rows);
        fill_rect(list_x + list_width + padding / 2, thumb_y, padding / 3 > 2 ? padding / 3 : 2, thumb_height, color_scrollbar);
    }

    // Preview of the selected entry or application
    if (ed.preview_icon != NULL) {
        int w, h;
        int size = MIN(panel_width / 2, geo.screen_height / 3);
        SDL_QueryTexture(ed.preview_icon, NULL, NULL, &w, &h);
        SDL_Rect rect = {panel_x + (panel_width - size) / 2, list_y, size, size};
        if (w > h)
            rect.h = size * h / w;
        else if (h > w)
            rect.w = size * w / h;
        rect.x = panel_x + (panel_width - rect.w) / 2;
        SDL_RenderCopy(renderer, ed.preview_icon, NULL, &rect);
    }
    int text_y = list_y + MIN(panel_width / 2, geo.screen_height / 3) + margin / 2;
    draw_text(&ed.preview_title, panel_x + (panel_width - ed.preview_title.w) / 2, text_y);
    draw_text(&ed.preview_cmd, panel_x + (panel_width - ed.preview_cmd.w) / 2, text_y + ed.preview_title.h);

    // Footer
    int footer_y = geo.screen_height - margin - ed.hints.h;
    draw_text(&ed.status_text, margin, footer_y - ed.status_text.h);
    draw_text(&ed.hints, margin, footer_y);

    // Restore the draw color used to clear the screen
    set_draw_color();
}
