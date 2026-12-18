#include <dirent.h>

#define CMD_SHUTDOWN "systemctl poweroff"
#define CMD_RESTART "systemctl reboot"
#define CMD_SLEEP "systemctl suspend"
#define EXT_DESKTOP ".desktop"
#define DELIMITER_ACTION ";"
#define DESKTOP_SECTION_HEADER "Desktop Entry"
#define DESKTOP_SECTION_HEADER_ACTION "Desktop Action %s"
#define KEY_EXEC "Exec"
#define KEY_STARTUP_WM_CLASS "StartupWMClass"
#define MAX_INI_SECTION 100

typedef struct {
    char section[MAX_INI_SECTION + 1];
    char *exec;
    char *wm_class;
} Desktop;

// Values parsed from a .desktop file when scanning for applications
typedef struct {
    char *name;
    char *name_lang;
    char *name_lang_short;
    char *icon;
    char *exec;
    char *type;
    char *only_show_in;
    char *not_show_in;
    bool no_display;
    bool hidden;
    const char *lang;
    const char *lang_short;
} DesktopApp;

char *find_icon(const char *icon);
