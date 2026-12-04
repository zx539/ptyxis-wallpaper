#pragma once
#include "pool.h"
#include <sys/stat.h>

#define PWALL_BUS_PREFIX "org.gnome.Ptyxis.Wallpaper.Instance."
#define PWALL_OBJECT "/org/gnome/Ptyxis/Wallpaper"
#define PWALL_INTERFACE "org.gnome.Ptyxis.Wallpaper"
#define PWALL_NO_TAB PWALL_INTERFACE ".NoSuchTab"
#define PWALL_REJECTED PWALL_INTERFACE ".Rejected"

typedef char *(*PwallSwitch) (int tty_fd, const char *name, GError **error);
typedef void (*PwallAdd) (int tty_fd, const char *path, GDBusMethodInvocation *invocation);
typedef GVariant *(*PwallPool) (int tty_fd, PwallPoolAction action,
                                const char *first, const char *second, GError **error);
void pwall_start_control (PwallSwitch switch_tab, PwallAdd add_tab, PwallPool pool_tab);
gboolean pwall_pty_matches (int master_fd, const struct stat *tty);
