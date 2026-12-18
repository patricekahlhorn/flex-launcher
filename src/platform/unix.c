#include <unistd.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <strings.h>
#include <ctype.h>
#include <SDL.h>
#ifdef HAVE_SYSTEMD
#include <systemd/sd-bus.h>
#endif
#include <ini.h>
#include "../launcher.h"
#include <launcher_config.h>
#include "unix.h"
#include "../util.h"
#include "../debug.h"
#include "platform.h"
#include "slideshow.h"

static int desktop_handler(void *user, const char *section, const char *name, const char *value);
static void strip_field_codes(char *cmd);
static bool ends_with(const char *string, const char *phrase);
static int image_filter(const struct dirent *file);
#ifdef HAVE_SYSTEMD
static void escape_unit_name_part(char *buffer, size_t size, const char *string);
static void get_application_id(char *buffer, size_t size, const char *cmd);
static bool move_to_systemd_scope(pid_t pid, const char *cmd);
static sd_bus *get_user_bus(void);
static bool run_or_raise(const char *file, const char *action, const char *exec, const char *wm_class);
#endif
static char **get_data_directories(const char *suffix, size_t *num_dirs);
static void free_directories(char **dirs, size_t num_dirs);

// A function to handle .desktop lines
static int desktop_handler(void *user, const char *section, const char *name, const char *value)
{
    Desktop *pdesktop = (Desktop*) user;
    if (!strcmp(pdesktop->section, section) && !strcmp(name, KEY_EXEC) && pdesktop->exec == NULL)
        pdesktop->exec = strdup(value);
    else if (!strcmp(section, DESKTOP_SECTION_HEADER) && !strcmp(name, KEY_STARTUP_WM_CLASS) && pdesktop->wm_class == NULL)
        pdesktop->wm_class = strdup(value);
    return 0;
}

// A function to determine if a file exists in the filesystem
bool file_exists(const char *path)
{
    return access(path, R_OK) ? false : true;
}

// A function to determine if a directory exists in the filesystem
bool directory_exists(const char *path)
{
    struct stat directory;
    return stat(path, &directory) == 0 && S_ISDIR(directory.st_mode) ? true : false;
}

// A function to remove field codes from .desktop file Exec line
static void strip_field_codes(char *cmd)
{
    size_t start = 0;
    for (size_t i = 0; i < strlen(cmd); i++) {
        if (cmd[i] == '%' && i > 0 && cmd[i - 1] == ' ')
            start = i;
        else if (start && i > start + 2 && cmd[i] != ' ') {
            strcpy(cmd + start, cmd + i);
            start = 0;
        }
    }
    if (start)
        cmd[start - 1] ='\0'; 
}

// A function to make a directory, including any intermediate
// directories if necessary
void make_directory(const char *directory) 
{
    char buffer[MAX_PATH_CHARS + 1];
    char *i = NULL;
    size_t length;
    snprintf(buffer, sizeof(buffer), "%s", directory);
    length = strlen(buffer);
    if (buffer[length - 1] == '/')
        buffer[length - 1] = '\0';
    for (i = buffer + 1; *i != '\0'; i++) {
        if (*i == '/') {
            *i = '\0';
            mkdir(buffer, S_IRWXU);
            *i = '/';
        }
    }
    mkdir(buffer, S_IRWXU);
}

// A function to determine if a string ends with a phrase
static bool ends_with(const char *string, const char *phrase)
{
    size_t len_string = strlen(string);
    size_t len_phrase = strlen(phrase);
    if (len_phrase > len_string)
        return false;
    char *p = (char*) string + len_string - len_phrase;
    return strcmp(p, phrase) ? false : true;
}

#ifdef HAVE_SYSTEMD
// A function to escape a string for use in a systemd unit name.
// Everything except [A-Za-z0-9:_.] is replaced by \xNN, so that '-' can be
// used as the separator in app-<launcher>-<application>-<pid>.scope
static void escape_unit_name_part(char *buffer, size_t size, const char *string)
{
    size_t length = 0;
    for (const unsigned char *p = (const unsigned char*) string; *p != '\0'; p++) {
        bool valid = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                     (*p >= '0' && *p <= '9') || *p == ':' || *p == '_' ||
                     (*p == '.' && p != (const unsigned char*) string);
        size_t needed = valid ? 1 : 4;
        if (length + needed >= size)
            break;
        if (valid)
            buffer[length++] = (char) *p;
        else {
            snprintf(buffer + length, 5, "\\x%02x", *p);
            length += 4;
        }
    }
    buffer[length] = '\0';
}

// A function to derive an application ID from a command: the desktop file
// ID for .desktop files, otherwise the basename of the executable
static void get_application_id(char *buffer, size_t size, const char *cmd)
{
    char tmp[MAX_PATH_CHARS + 1];
    copy_string(tmp, cmd, sizeof(tmp));

    // Cut off a desktop action, then any command line arguments
    tmp[strcspn(tmp, DELIMITER_ACTION)] = '\0';
    if (!ends_with(tmp, EXT_DESKTOP))
        tmp[strcspn(tmp, " ")] = '\0';
    char *start = strrchr(tmp, '/');
    start = start == NULL ? tmp : start + 1;
    if (ends_with(start, EXT_DESKTOP))
        start[strlen(start) - strlen(EXT_DESKTOP)] = '\0';
    if (*start == '\0')
        start = "application";
    escape_unit_name_part(buffer, size, start);
}
#endif

#ifdef HAVE_SYSTEMD
// A function to move a process into its own transient systemd scope unit by
// calling StartTransientUnit on the systemd user manager over D-Bus. This
// detaches the application from the launcher's cgroup, the same way desktop
// environments launch applications.
// A function to get the connection to the D-Bus user bus, opened once
static sd_bus *get_user_bus()
{
    static sd_bus *bus = NULL;
    static bool bus_failed = false;
    if (bus == NULL && !bus_failed) {
        int rc = sd_bus_open_user(&bus);
        if (rc < 0) {
            log_debug("Could not connect to the D-Bus user bus (%s)", strerror(-rc));
            bus = NULL;
            bus_failed = true;
        }
    }
    return bus;
}

static bool move_to_systemd_scope(pid_t pid, const char *cmd)
{
    sd_bus *bus = get_user_bus();
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *message = NULL;
    sd_bus_message *reply = NULL;
    char app_id[256];
    char launcher_id[64];
    char unit_name[400];
    int rc;

    if (bus == NULL)
        return false;

    get_application_id(app_id, sizeof(app_id), cmd);
    escape_unit_name_part(launcher_id, sizeof(launcher_id), EXECUTABLE_TITLE);
    snprintf(unit_name, sizeof(unit_name), "app-%s-%s-%d.scope", launcher_id, app_id, (int) pid);

    // StartTransientUnit(in s name, in s mode, in a(sv) properties, in a(sa(sv)) aux, out o job)
    rc = sd_bus_message_new_method_call(bus,
             &message,
             "org.freedesktop.systemd1",
             "/org/freedesktop/systemd1",
             "org.freedesktop.systemd1.Manager",
             "StartTransientUnit"
         );
    if (rc >= 0)
        rc = sd_bus_message_append(message, "ss", unit_name, "fail");
    if (rc >= 0)
        rc = sd_bus_message_open_container(message, 'a', "(sv)");
    if (rc >= 0)
        rc = sd_bus_message_append(message, "(sv)", "PIDs", "au", 1, (uint32_t) pid);
    if (rc >= 0)
        rc = sd_bus_message_append(message, "(sv)", "Description", "s", cmd);
    if (rc >= 0)
        rc = sd_bus_message_append(message, "(sv)", "CollectMode", "s", "inactive-or-failed");
    if (rc >= 0)
        rc = sd_bus_message_close_container(message);
    if (rc >= 0)
        rc = sd_bus_message_append(message, "a(sa(sv))", 0);
    if (rc >= 0)
        rc = sd_bus_call(bus, message, 2 * 1000 * 1000, &error, &reply);

    if (rc < 0)
        log_error("Could not create systemd scope for '%s': %s",
            cmd,
            error.message != NULL ? error.message : strerror(-rc)
        );
    else
        log_debug("Moved application into systemd scope %s", unit_name);

    sd_bus_error_free(&error);
    sd_bus_message_unref(message);
    sd_bus_message_unref(reply);
    return rc >= 0;
}
#endif

#ifdef HAVE_SYSTEMD
// A function to check if a .desktop file is in one of the XDG applications
// directories, so that GNOME Shell knows it by its desktop file ID
static bool in_applications_directory(const char *file)
{
    bool found = false;
    size_t num_dirs;
    char **dirs = get_data_directories("applications", &num_dirs);
    const char *base = strrchr(file, '/');
    for (size_t i = 0; i < num_dirs && base != NULL && !found; i++) {
        size_t length = strlen(dirs[i]);
        found = (size_t) (base - file) == length && !strncmp(file, dirs[i], length);
    }
    free_directories(dirs, num_dirs);
    return found;
}

// A function to add a window class candidate (and its lowercase version)
// to a list, skipping empty strings, duplicates and generic program names
static void add_wm_candidate(char candidates[][MAX_INI_SECTION + 1], size_t *count, size_t max, const char *value, size_t length)
{
    static const char *generic[] = {"sh", "bash", "env", "flatpak", "snap", "python3", "python", "java"};
    if (length == 0 || length > MAX_INI_SECTION)
        return;
    char buffer[MAX_INI_SECTION + 1];
    memcpy(buffer, value, length);
    buffer[length] = '\0';
    for (size_t i = 0; i < sizeof(generic) / sizeof(generic[0]); i++) {
        if (!strcmp(buffer, generic[i]))
            return;
    }
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            for (char *c = buffer; *c != '\0'; c++)
                *c = (char) tolower((unsigned char) *c);
        }
        bool duplicate = false;
        for (size_t i = 0; i < *count && !duplicate; i++)
            duplicate = !strcmp(candidates[i], buffer);
        if (!duplicate && *count < max)
            copy_string(candidates[(*count)++], buffer, MAX_INI_SECTION + 1);
    }
}

// A function to build a regular expression for run-or-raise that matches a
// window class exactly against any of: StartupWMClass, the desktop file ID,
// and the program of the Exec line (for Flatpaks, its --command or app ID)
static char *build_wm_class_regex(const char *id, const char *exec, const char *wm_class)
{
    char candidates[8][MAX_INI_SECTION + 1];
    size_t count = 0;
    size_t max = sizeof(candidates) / sizeof(candidates[0]);

    if (wm_class != NULL)
        add_wm_candidate(candidates, &count, max, wm_class, strlen(wm_class));
    size_t id_length = strlen(id);
    if (ends_with(id, EXT_DESKTOP))
        id_length -= strlen(EXT_DESKTOP);
    add_wm_candidate(candidates, &count, max, id, id_length);

    // Program of the Exec line, skipping "env" and VAR=value arguments
    char *tmp = strdup(exec);
    bool flatpak = false;
    bool program_found = false;
    char *save = NULL;
    for (char *token = strtok_r(tmp, " \t", &save); token != NULL; token = strtok_r(NULL, " \t", &save)) {
        const char *name = strrchr(token, '/');
        name = name != NULL ? name + 1 : token;
        if (flatpak) {
            if (!strncmp(token, "--command=", 10)) {
                add_wm_candidate(candidates, &count, max, token + 10, strlen(token + 10));
                break;
            }
            continue;
        }
        if (program_found)
            break;
        if (!strcmp(name, "env") || strchr(token, '=') != NULL)
            continue;
        if (!strcmp(name, "flatpak"))
            flatpak = true;
        else {
            add_wm_candidate(candidates, &count, max, name, strlen(name));
            program_found = true;
        }
    }
    free(tmp);
    if (count == 0)
        return NULL;

    // Assemble /^(a|b|c)$/ with regex special characters escaped. The line
    // format of the extension doesn't allow quotes or commas in a field.
    size_t size = 8;
    for (size_t i = 0; i < count; i++)
        size += 2 * strlen(candidates[i]) + 1;
    char *regex = malloc(size);
    char *r = regex;
    r += sprintf(r, "/^(");
    for (size_t i = 0; i < count; i++) {
        if (strpbrk(candidates[i], "\",") != NULL)
            continue;
        if (r[-1] != '(')
            *r++ = '|';
        for (const char *c = candidates[i]; *c != '\0'; c++) {
            if (strchr("\\^$.|?*+()[]{}/", *c) != NULL)
                *r++ = '\\';
            *r++ = *c;
        }
    }
    if (r[-1] == '(') {
        free(regex);
        return NULL;
    }
    sprintf(r, ")$/");
    return regex;
}

// A function to switch to an application's window if it is already running,
// like the GNOME dash does, using the run-or-raise GNOME Shell extension
// (https://github.com/CZ-NIC/run-or-raise) with its D-Bus interface enabled.
// If no window matches, the extension starts the application: through GNOME
// Shell by its desktop file ID, or for desktop actions and files outside the
// applications directories, through its command in a transient systemd scope.
// Returns false if the extension is not available.
static bool run_or_raise(const char *file, const char *action, const char *exec, const char *wm_class)
{
    sd_bus *bus = get_user_bus();
    if (bus == NULL)
        return false;

    // Desktop file ID
    char id[MAX_PATH_CHARS + 1];
    const char *base = strrchr(file, '/');
    copy_string(id, base != NULL ? base + 1 : file, sizeof(id));

    // Window class to look for. StartupWMClass is often wrong or missing
    // (e.g. a Qt app's class is its program name), so match any candidate
    char *wm_needle = build_wm_class_regex(id, exec, wm_class);

    // Command to run if no window matches
    char *command = NULL;
    if (action == NULL && in_applications_directory(file))
        command = strdup(id);
    else {
        // Quote for GLib's shell parser: ' -> '\''
        size_t length = strlen(exec);
        char *quoted = malloc(length * 4 + 3);
        char *q = quoted;
        *q++ = '\'';
        for (const char *c = exec; *c != '\0'; c++) {
            if (*c == '\'') {
                memcpy(q, "'\\''", 4);
                q += 4;
            }
            else
                *q++ = *c;
        }
        *q++ = '\'';
        *q = '\0';
        sprintf_alloc(&command, "systemd-run --user --scope --collect --quiet -- sh -c %s", quoted);
        free(quoted);
    }

    // The extension's line format is "shortcut,command,wm_class,title". Fields
    // may be quoted to contain commas, but can't contain quotes themselves.
    bool ok = false;
    if (strchr(command, '"') == NULL && wm_needle != NULL) {
        char *line = NULL;
        sprintf_alloc(&line, ",\"%s\",\"%s\",", command, wm_needle);
        sd_bus_error error = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        int rc = sd_bus_call_method(bus,
                     "org.gnome.Shell",
                     "/org/gnome/Shell/Extensions/RunOrRaise",
                     "org.gnome.Shell.Extensions.RunOrRaise",
                     "Call",
                     &error,
                     &reply,
                     "s",
                     line
                 );
        if (rc >= 0) {
            log_debug("Run or raise: %s", line);
            ok = true;
        }
        else
            log_debug("run-or-raise extension not available: %s",
                error.message != NULL ? error.message : strerror(-rc));
        sd_bus_error_free(&error);
        sd_bus_message_unref(reply);
        free(line);
    }
    free(wm_needle);
    free(command);
    return ok;
}
#endif

// A function to launch an external application
bool start_process(char *cmd, bool application)
{
    // Check if the command is an XDG .desktop file
    char *exec = NULL;
    char *original_cmd = cmd;
    char *tmp = strdup(cmd);
    char *file = strtok(tmp, DELIMITER_ACTION);
    if (file != NULL && ends_with(file, EXT_DESKTOP)) {
        Desktop desktop;
        desktop.exec = NULL;
        desktop.wm_class = NULL;

        // Parse the desktop action from the command (if any)
        const char* const action = strtok(NULL, DELIMITER_ACTION);
        if (action == NULL)
            copy_string(desktop.section, DESKTOP_SECTION_HEADER, sizeof(desktop.section));
        else
            snprintf(desktop.section, sizeof(desktop.section), DESKTOP_SECTION_HEADER_ACTION, action);

        // Parse the .desktop file for the Exec line value
        int error = ini_parse(file, desktop_handler, &desktop);
        if (error < 0) {
            log_error("Desktop file '%s' not found", file);
            free(tmp);
            return false;
        }
        if (desktop.exec == NULL) {
            log_debug("No Exec line found in desktop file '%s'", cmd);
            free(desktop.wm_class);
            free(tmp);
            return false;
        }
        exec = desktop.exec;
        strip_field_codes(exec);
        cmd = exec;

#ifdef HAVE_SYSTEMD
        // Switch to the application if it's already running
        if (application && run_or_raise(file, action, exec, desktop.wm_class)) {
            free(desktop.wm_class);
            free(tmp);
            free(exec);
            return true;
        }
#endif
        free(desktop.wm_class);
    }
    free(tmp);

    // The child waits on this pipe until the parent has moved it into its
    // systemd scope, so that any processes it spawns end up in the scope too
    int sync_pipe[2] = {-1, -1};
#ifdef HAVE_SYSTEMD
    if (pipe(sync_pipe) == -1)
        sync_pipe[0] = sync_pipe[1] = -1;
#endif

    // Fork new system shell process
    pid_t child_pid = fork();
    switch(child_pid) {
        case -1:
            log_error("Could not fork new process for application");
            if (sync_pipe[0] != -1) {
                close(sync_pipe[0]);
                close(sync_pipe[1]);
            }
            free(exec);
            return false;

        // Child process
        case 0:
            if (sync_pipe[0] != -1) {
                char c;
                close(sync_pipe[1]);
                while (read(sync_pipe[0], &c, 1) == -1 && errno == EINTR);
                close(sync_pipe[0]);
            }
            setpgid(0, 0);
            const char *file = "/bin/sh";
            const char *args[] = {
                "sh",
                "-c", 
                cmd, 
                NULL
            };
            execvp(file, (char* const*) args);
            _exit(127);

        // Parent process
        default:
#ifdef HAVE_SYSTEMD
            if (sync_pipe[0] != -1) {
                close(sync_pipe[0]);
                move_to_systemd_scope(child_pid, original_cmd);
                close(sync_pipe[1]); // Releases the child
            }
#else
            UNUSED(original_cmd);
#endif
            if (!application) {
                free(exec);
                return true;
            }

            // Check to see if the shell successfully launched
            int status;
            SDL_Delay(10);
            if (waitpid(child_pid, &status, WNOHANG) == child_pid &&
            WIFEXITED(status) && WEXITSTATUS(status) > 126) {
                log_error("Application failed to launch");
                free(exec);
                return false;
            }
            log_debug("Application launched successfully");
            break;
    }
    free(exec);
    return true;
}

// A function to add a directory to a list of search directories, skipping duplicates
static void add_search_directory(char ***dirs, size_t *num_dirs, const char *base, const char *suffix)
{
    if (base == NULL || base[0] != '/')
        return;
    char path[MAX_PATH_CHARS + 1];
    join_paths(path, sizeof(path), 2, base, suffix);
    for (size_t i = 0; i < *num_dirs; i++) {
        if (!strcmp((*dirs)[i], path))
            return;
    }
    *dirs = realloc(*dirs, (*num_dirs + 1) * sizeof(char*));
    (*dirs)[(*num_dirs)++] = strdup(path);
}

// A function to get the XDG data directories (most important first),
// with a suffix such as "applications" or "icons" appended
static char **get_data_directories(const char *suffix, size_t *num_dirs)
{
    char **dirs = NULL;
    char buffer[MAX_PATH_CHARS + 1];
    const char *home = getenv("HOME");
    *num_dirs = 0;

    // User data directory
    const char *data_home = getenv("XDG_DATA_HOME");
    if (data_home != NULL && data_home[0] != '\0')
        add_search_directory(&dirs, num_dirs, data_home, suffix);
    else if (home != NULL) {
        join_paths(buffer, sizeof(buffer), 3, home, ".local", "share");
        add_search_directory(&dirs, num_dirs, buffer, suffix);
    }

    // System data directories
    const char *data_dirs = getenv("XDG_DATA_DIRS");
    if (data_dirs == NULL || data_dirs[0] == '\0')
        data_dirs = "/usr/local/share:/usr/share";
    char *tmp = strdup(data_dirs);
    for (char *dir = strtok(tmp, ":"); dir != NULL; dir = strtok(NULL, ":"))
        add_search_directory(&dirs, num_dirs, dir, suffix);
    free(tmp);

    // Flatpak and Snap exports, in case the launcher was started without them in XDG_DATA_DIRS
    if (home != NULL) {
        join_paths(buffer, sizeof(buffer), 6, home, ".local", "share", "flatpak", "exports", "share");
        add_search_directory(&dirs, num_dirs, buffer, suffix);
    }
    add_search_directory(&dirs, num_dirs, "/var/lib/flatpak/exports/share", suffix);
    if (!strcmp(suffix, "applications"))
        add_search_directory(&dirs, num_dirs, "/var/lib/snapd/desktop", suffix);
    return dirs;
}

static void free_directories(char **dirs, size_t num_dirs)
{
    for (size_t i = 0; i < num_dirs; i++)
        free(dirs[i]);
    free(dirs);
}

// A function to check a path for an icon with one of the supported extensions
static char *try_icon_path(const char *dir, const char *icon)
{
    static const char *icon_extensions[] = {".png", ".svg"};
    char path[MAX_PATH_CHARS + 1];
    char file[MAX_PATH_CHARS + 1];
    for (size_t i = 0; i < sizeof(icon_extensions) / sizeof(icon_extensions[0]); i++) {
        snprintf(file, sizeof(file), "%s%s", icon, icon_extensions[i]);
        join_paths(path, sizeof(path), 2, dir, file);
        if (file_exists(path))
            return strdup(path);
    }
    return NULL;
}

// A function to find the image file for an XDG icon name.
// Large PNGs are preferred because SVGs are rasterized at their native size.
char *find_icon(const char *icon)
{
    static const char *sizes[] = {
        "512x512", "256x256", "192x192", "128x128", "scalable", "96x96", "72x72", "64x64", "48x48"
    };
    static const char *themes[] = {"hicolor", "Adwaita", "breeze"};
    char dir[MAX_PATH_CHARS + 1];
    char *path = NULL;

    if (icon == NULL || icon[0] == '\0')
        return NULL;
    if (icon[0] == '/')
        return file_exists(icon) ? strdup(icon) : NULL;

    size_t num_dirs;
    char **dirs = get_data_directories("icons", &num_dirs);
    const char *home = getenv("HOME");
    if (home != NULL) {
        join_paths(dir, sizeof(dir), 2, home, ".icons");
        add_search_directory(&dirs, &num_dirs, dir, "");
    }

    for (size_t t = 0; t < sizeof(themes) / sizeof(themes[0]) && path == NULL; t++) {
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]) && path == NULL; s++) {
            for (size_t d = 0; d < num_dirs && path == NULL; d++) {
                join_paths(dir, sizeof(dir), 4, dirs[d], themes[t], sizes[s], "apps");
                path = try_icon_path(dir, icon);
            }
        }
    }
    free_directories(dirs, num_dirs);

    // Legacy pixmaps directory
    if (path == NULL) {
        join_paths(dir, sizeof(dir), 2, "/usr/share/pixmaps", icon);
        path = file_exists(dir) && strchr(icon, '.') != NULL ? strdup(dir) : try_icon_path("/usr/share/pixmaps", icon);
    }
    return path;
}

// A function to handle lines of a .desktop file when scanning for applications
static int desktop_app_handler(void *user, const char *section, const char *name, const char *value)
{
    DesktopApp *app = (DesktopApp*) user;
    char key[MAX_INI_SECTION + 1];
    if (strcmp(section, DESKTOP_SECTION_HEADER))
        return 1;

#define SET_STRING(field) do { free(app->field); app->field = strdup(value); } while (0)
    if (!strcmp(name, "Name"))
        SET_STRING(name);
    else if (!strcmp(name, "Icon"))
        SET_STRING(icon);
    else if (!strcmp(name, KEY_EXEC))
        SET_STRING(exec);
    else if (!strcmp(name, "Type"))
        SET_STRING(type);
    else if (!strcmp(name, "OnlyShowIn"))
        SET_STRING(only_show_in);
    else if (!strcmp(name, "NotShowIn"))
        SET_STRING(not_show_in);
    else if (!strcmp(name, "NoDisplay"))
        app->no_display = !strcmp(value, "true");
    else if (!strcmp(name, "Hidden"))
        app->hidden = !strcmp(value, "true");
    else if (app->lang != NULL) {
        snprintf(key, sizeof(key), "Name[%s]", app->lang);
        if (!strcmp(name, key))
            SET_STRING(name_lang);
        else if (app->lang_short != NULL) {
            snprintf(key, sizeof(key), "Name[%s]", app->lang_short);
            if (!strcmp(name, key))
                SET_STRING(name_lang_short);
        }
    }
#undef SET_STRING
    return 1;
}

// A function to check if one of the current desktops (XDG_CURRENT_DESKTOP,
// colon-separated) is in a semicolon-separated list from a .desktop file
static bool desktop_in_list(const char *list)
{
    const char *current = getenv("XDG_CURRENT_DESKTOP");
    if (current == NULL || current[0] == '\0')
        return false;
    bool found = false;
    char *desktops = strdup(current);
    char *save_desktops = NULL;
    for (char *desktop = strtok_r(desktops, ":", &save_desktops); desktop != NULL && !found;
    desktop = strtok_r(NULL, ":", &save_desktops)) {
        char *entries = strdup(list);
        char *save_entries = NULL;
        for (char *entry = strtok_r(entries, ";", &save_entries); entry != NULL && !found;
        entry = strtok_r(NULL, ";", &save_entries))
            found = !strcasecmp(entry, desktop);
        free(entries);
    }
    free(desktops);
    return found;
}

static int compare_apps(const void *a, const void *b)
{
    return strcasecmp(((const AppInfo*) a)->name, ((const AppInfo*) b)->name);
}

// A function to find the installed applications from the XDG .desktop files
AppInfo *scan_applications(size_t *num_apps)
{
    AppInfo *apps = NULL;
    size_t capacity = 0;
    char path[MAX_PATH_CHARS + 1];
    *num_apps = 0;

    // Get the user's language, e.g. "de_DE" and "de" from "de_DE.UTF-8"
    char lang[32] = "";
    char lang_short[32] = "";
    const char *env_lang = getenv("LC_MESSAGES");
    if (env_lang == NULL || env_lang[0] == '\0')
        env_lang = getenv("LANG");
    if (env_lang != NULL) {
        copy_string(lang, env_lang, sizeof(lang));
        lang[strcspn(lang, ".@")] = '\0';
        copy_string(lang_short, lang, sizeof(lang_short));
        lang_short[strcspn(lang_short, "_")] = '\0';
    }

    // Desktop file IDs that were already seen. Directories are scanned from
    // most to least important, so the first file with an ID wins.
    char **seen = NULL;
    size_t num_seen = 0;

    size_t num_dirs;
    char **dirs = get_data_directories("applications", &num_dirs);
    for (size_t d = 0; d < num_dirs; d++) {
        struct dirent **files;
        int num_files = scandir(dirs[d], &files, NULL, alphasort);
        if (num_files < 0)
            continue;
        for (int f = 0; f < num_files; f++) {
            const char *id = files[f]->d_name;
            bool skip = !ends_with(id, EXT_DESKTOP);
            for (size_t i = 0; i < num_seen && !skip; i++)
                skip = !strcmp(seen[i], id);
            if (skip) {
                free(files[f]);
                continue;
            }
            seen = realloc(seen, (num_seen + 1) * sizeof(char*));
            seen[num_seen++] = strdup(id);

            join_paths(path, sizeof(path), 2, dirs[d], id);
            DesktopApp app = {
                .lang = lang[0] ? lang : NULL,
                .lang_short = lang_short[0] && strcmp(lang, lang_short) ? lang_short : NULL
            };
            ini_parse(path, desktop_app_handler, &app);

            // Hidden/NoDisplay entries still shadow entries with the same ID
            const char *name = app.name_lang ? app.name_lang : app.name_lang_short ? app.name_lang_short : app.name;
            bool shown = !app.no_display && !app.hidden &&
                         (app.only_show_in == NULL || desktop_in_list(app.only_show_in)) &&
                         (app.not_show_in == NULL || !desktop_in_list(app.not_show_in));
            if (name != NULL && app.exec != NULL && shown && app.type != NULL && !strcmp(app.type, "Application")) {
                if (*num_apps == capacity) {
                    capacity = capacity ? capacity * 2 : 64;
                    apps = realloc(apps, capacity * sizeof(AppInfo));
                }
                apps[*num_apps] = (AppInfo) {
                    .name = strdup(name),
                    .icon_path = find_icon(app.icon),
                    .cmd = strdup(path)
                };
                (*num_apps)++;
            }
            free(app.name);
            free(app.name_lang);
            free(app.name_lang_short);
            free(app.icon);
            free(app.exec);
            free(app.type);
            free(app.only_show_in);
            free(app.not_show_in);
            free(files[f]);
        }
        free(files);
    }
    free_directories(dirs, num_dirs);
    for (size_t i = 0; i < num_seen; i++)
        free(seen[i]);
    free(seen);

    if (*num_apps > 1)
        qsort(apps, *num_apps, sizeof(AppInfo), compare_apps);
    return apps;
}

// A function to free the list of applications
void free_applications(AppInfo *apps, size_t num_apps)
{
    for (size_t i = 0; i < num_apps; i++) {
        free(apps[i].name);
        free(apps[i].icon_path);
        free(apps[i].cmd);
    }
    free(apps);
}

// A function to determine if a file is an image file
int image_filter(const struct dirent *file)
{
    size_t len_file = strlen(file->d_name);
    size_t len_extension;
    for (size_t i = 0; i < NUM_IMAGE_EXTENSIONS; i++) {
        len_extension = strlen(extensions[i]);
        if (len_file > len_extension && 
        !strcmp(file->d_name + len_file - len_extension, extensions[i]))
            return 1;
    }
    return 0;
}

// A function to scan a directory for images
void scan_slideshow_directory(Slideshow *slideshow, const char *directory)
{
    struct dirent **files;
    slideshow->num_images = scandir(directory, &files, image_filter, NULL);
    slideshow->images = malloc((size_t) slideshow->num_images * sizeof(char*));
    char file_path[MAX_PATH_CHARS + 1];
    for (int i = 0; i < slideshow->num_images; i++) {
        join_paths(file_path, sizeof(file_path), 2, directory, files[i]->d_name);
        slideshow->images[i] = strdup(file_path);
        free(files[i]);
    }
    free(files);
}

void get_region(char *buffer)
{
    char *lang = getenv("LANG");
    char *token = strtok(lang, "_");
    if (token == NULL)
        return;
    token = strtok(NULL, ".");
    if (token != NULL && strlen(token) == 2)
        copy_string(buffer, token, 3);
}

// A function to shutdown the computer
void scmd_shutdown()
{
    start_process(CMD_SHUTDOWN, false);
}

// A function to restart the computer
void scmd_restart()
{
    start_process(CMD_RESTART, false);
}

// A function to put the computer to sleep
void scmd_sleep()
{
    start_process(CMD_SLEEP, false);
}

// A function to print usage to the command line
void print_usage()
{
    printf("Usage: " EXECUTABLE_TITLE " [OPTIONS]\n");
    printf("  -c p, --config=p   Load config file from path p.\n");
    printf("  -d,   --debug      Enable debug messages.\n");
    printf("  -h,   --help       Show this help message.\n");
    printf("  -v,   --version    Print version information.\n");
}
