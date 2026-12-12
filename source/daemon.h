#ifndef EZREMOTE_DAEMON_H
#define EZREMOTE_DAEMON_H

#include <string>

bool update_assets(const std::string &title_id, const std::string &eboot_name);

bool start_daemon(const std::string &title_id);

int start_self(const std::string &self_path, const char *argv[]);
#endif
