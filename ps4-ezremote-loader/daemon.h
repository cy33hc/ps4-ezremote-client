#ifndef EZREMOTE_LOADER_DAEMON_H
#define EZREMOTE_LOADER_DAEMON_H

#include <stdbool.h>

#define EZREMOTE_LOADER_DAEMON_TITLE "EZRC00001"
#define EZREMOTE_LOADER_DAEMON_EBOOT "ezremote_client_webui"

void Notify(const char *fmt, ...);
bool is_headless_mode(void);
int update_assets(const char *title_id, const char *eboot_name);
bool launch_daemon(const char *title_id);
bool daemon_needs_update(const char *title_id, const char *eboot_name);
bool stop_daemon(void);

#endif
