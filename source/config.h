#ifndef EZ_CONFIG_H
#define EZ_CONFIG_H

#include <string>
#include <vector>
#include <string>
#include <algorithm>
#include <map>
#include <set>

#include "clients/remote_client.h"

#define APP_TITLE_ID "RMTC00001"
#define APP_ID "ezremote-client"
#define DATA_PATH "/data/" APP_ID
#define CONFIG_INI_FILE DATA_PATH "/config.ini"
#define COOKIE_FILE DATA_PATH "/cookies.txt"
#define TMP_EDITOR_FILE DATA_PATH "/tmp_editor.txt"
#define TMP_SFO_PATH DATA_PATH "/tmp_pkg.sfo"
#define TMP_ICON_PATH DATA_PATH "/tmp_icon.png"
#define TMP_FOLDER_PATH DATA_PATH "/tmp"

#define DAEMON_PATH "/system/vsh/app"
#define EZREMOTE_CLIENT_DAEMON_TITLE_ID "EZRC00001"
#define EZREMOTE_SERVER_DAEMON_TITLE_ID "EZSV00001"
#define EZREMOTE_CLIENT_DAEMON_SELF "ezremote_client_webui"
#define EZREMOTE_SERVER_DAEMON_SELF "ezremote-server"

#ifdef EZREMOTE_HEADLESS_APP
#define SERVER_ELF_PATH DAEMON_PATH "/" EZREMOTE_CLIENT_DAEMON_TITLE_ID "/daemon/ezremote-server.elf"
#define WEB_ASSETS_ROOT DAEMON_PATH "/" EZREMOTE_CLIENT_DAEMON_TITLE_ID "/assets"
#define WEB_VERSION_FILE DAEMON_PATH "/" EZREMOTE_CLIENT_DAEMON_TITLE_ID "/version.txt"
#else
#define SERVER_ELF_PATH "/mnt/sandbox/pfsmnt/RMTC00001-app0/daemon/ezremote-server.elf"
#define WEB_ASSETS_ROOT "/mnt/sandbox/pfsmnt/RMTC00001-app0/assets"
#define WEB_VERSION_FILE DATA_PATH "/version.txt"
#endif

#define CONFIG_GLOBAL "Global"

#define CONFIG_SHOW_HIDDEN_FILES "show_hidden_files"

#define CONFIG_GOOGLE "Google"
#define CONFIG_GOOGLE_CLIENT_ID "google_client_id"
#define CONFIG_GOOGLE_CLIENT_SECRET "google_client_secret"
#define CONFIG_GOOGLE_PERMISSIONS "google_client_permissions"
#define CONFIG_GOOGLE_ACCESS_TOKEN "google_access_token"
#define CONFIG_GOOGLE_REFRESH_TOKEN "google_refresh_token"
#define CONFIG_GOOGLE_TOKEN_EXPIRY "google_token_expiry"

#define GOOGLE_OAUTH_HOST "https://oauth2.googleapis.com"
#define GOOGLE_AUTH_URL "https://accounts.google.com/o/oauth2/v2/auth"
#define GOOGLE_API_URL "https://www.googleapis.com"
#define GOOGLE_DRIVE_API_PATH "/drive/v2/files"
#define GOOGLE_DRIVE_BASE_URL "https://drive.google.com"
#define GOOGLE_PERM_DRIVE "drive"
#define GOOGLE_PERM_DRIVE_APPDATA "drive.appdata"
#define GOOGLE_PERM_DRIVE_FILE "drive.file"
#define GOOGLE_PERM_DRIVE_METADATA "drive.metadata"
#define GOOGLE_PERM_DRIVE_METADATA_RO "drive.metadata.readonly"
#define GOOGLE_DEFAULT_PERMISSIONS GOOGLE_PERM_DRIVE

#define CONFIG_HTTP_SERVER "HttpServer"
#define CONFIG_HTTP_SERVER_PORT "http_server_port"
#define CONFIG_HTTP_SERVER_COMPRESSED_FILE_PATH "compressed_files_path"
#define CONFIG_DEFAULT_COMPRESSED_FILE_PATH DATA_PATH "/compressed_files"

#define CONFIG_REMOTE_SERVER_NAME "remote_server_name"
#define CONFIG_REMOTE_SERVER_URL "remote_server_url"
#define CONFIG_REMOTE_SERVER_USER "remote_server_user"
#define CONFIG_REMOTE_SERVER_PASSWORD "remote_server_password"
#define CONFIG_REMOTE_SERVER_HTTP_PORT "remote_server_http_port"
#define CONFIG_ENABLE_RPI "remote_server_enable_rpi"
#define CONFIG_REMOTE_HTTP_SERVER_TYPE "remote_server_http_server_type"
#define CONFIG_REMOTE_DEFAULT_DIRECTORY "remote_server_default_directory"
#define CONFIG_REMOTE_ENABLE_DISK_CACHE "remote_server_enable_disk_cache"
#define CONFIG_REMOTE_TRANSFER_RETRIES "remote_server_transfer_retries"
#define CONFIG_REMOTE_PARALLEL_DOWNLOAD_THREADS "remote_server_parallel_download_threads"

#define CONFIG_ALLDEBRID_API_KEY "alldebrid_api_key"
#define CONFIG_REALDEBRID_API_KEY "realdebrid_api_key"

#define CONFIG_VERSION "config_version"
#define CONFIG_VERSION_NUM 1

#define CONFIG_FAVORITE_URLS "favorite_urls"
#define MAX_FAVORITE_URLS 30
#define CONFIG_MAX_EDIT_FILE_SIZE "max_edit_file_size"

#define CONFIG_LAST_SITE "last_site"
#define CONFIG_WEB_LAST_SITE "web_last_site"
#define CONFIG_WEB_PASSWORD "web_password"
#define CONFIG_WEB_SESSION_TIMEOUT "web_session_timeout"
#define CONFIG_AUTO_DELETE_TMP_PKG "auto_delete_tmp_pkg"

#define CONFIG_LOCAL_DIRECTORY "local_directory"
#define CONFIG_TMP_FOLDER_PATH "temp_folder"

#define CONFIG_LANGUAGE "language"
#define CONFIG_RESUME_FILE_SIZE "resume_file_size"
#define CONFIG_TRANSFER_RETRIES "transfer_retries"
// Transfers larger than this go through the resumable .part pipeline; the
// default matches the switch port so big PKGs survive a dropped connection.
#define DEFAULT_RESUME_FILE_SIZE (100 * 1024 * 1024)
#define DEFAULT_TRANSFER_RETRIES 3
// Large range-honouring downloads split the file into this many partitions,
// one streaming connection each. Clamped to 1..MAX_PARALLEL_DOWNLOAD_THREADS.
#define CONFIG_PARALLEL_DOWNLOAD_THREADS "parallel_download_threads"
#define DEFAULT_PARALLEL_DOWNLOAD_THREADS 2
#define MAX_PARALLEL_DOWNLOAD_THREADS 6

#define CONFIG_ENABLE_BG_DOWNLOAD "enable_background_download"
#define CONFIG_SHOW_ACTIVITY_DIALOG "show_activity_dialog"
#define CONFIG_HEADLESS_MODE "headless_mode"
#define CONFIG_BG_DOWNLOAD_SIZE "minimum_backgrond_file_size"

#define HTTP_SERVER_APACHE "Apache"
#define HTTP_SERVER_MS_IIS "Microsoft IIS"
#define HTTP_SERVER_NGINX "Nginx"
#define HTTP_SERVER_NPX_SERVE "Serve"
#define HTTP_SERVER_RCLONE "RClone"
#define HTTP_SERVER_ARCHIVEORG "Archive.org"
#define HTTP_SERVER_MYRIENT "Myrient"
#define HTTP_SERVER_GITHUB "Github"

#define EZREMOTE_SERVER_REQUIRED_VERSION "1.09"

#define MAX_EDIT_FILE_SIZE 32768

struct GoogleAccountInfo
{
    char access_token[256];
    char refresh_token[256];
    uint64_t token_expiry;
};

struct GoogleAppInfo
{
    char client_id[140];
    char client_secret[64];
    char permissions[92];
};

struct RemoteSettings
{
    char site_name[32];
    char server[256];
    char username[33];
    // Encrypted passwords are base64-expanded; leave room for long ones.
    char password[512];
    ClientType type;
    bool enable_rpi;
    uint32_t supported_actions;
    char http_server_type[24];
    GoogleAccountInfo gg_account;
    char default_directory[256];
    bool enable_disk_cache;
    // Extra attempts after the first for resumable transfers of this server,
    // and the worker count for its parallel downloads. Seeded from the
    // [Global] defaults when the site section has no value yet.
    int transfer_retries;
    int parallel_download_threads;
};

struct PackageUrlInfo
{
    char url[512];
    char username[33];
    char password[25];
    bool enable_alldebrid;
    bool enable_realdebrid;
    bool enable_disk_cache;
    bool enable_rpi;
};

extern std::vector<std::string> sites;
extern std::vector<std::string> http_servers;
extern std::set<std::string> text_file_extensions;
extern std::set<std::string> image_file_extensions;
extern std::map<std::string, RemoteSettings> site_settings;
extern char local_directory[255];
extern char remote_directory[255];
extern char app_ver[6];
extern char last_site[32];
extern char web_last_site[32];
// Decrypted web UI password; persisted encrypted, empty = no protection.
extern char web_password[256];
// Minutes of inactivity before a web session expires.
extern int web_session_timeout;
extern char display_site[32];
extern std::vector<std::string> langs;
extern char language[128];
extern RemoteSettings *remote_settings;
extern RemoteClient *remoteclient;
extern PackageUrlInfo install_pkg_url;
extern char favorite_urls[MAX_FAVORITE_URLS][512];
extern bool auto_delete_tmp_pkg;
extern int max_edit_file_size;
// Transfers above this size download/upload through a .part file that is
// resumed after a failure; retries count extra attempts after the first.
// transfer_retries and parallel_download_threads are per-server now; the
// globals remain as the defaults that seed each site's values.
extern int resume_file_size;
extern int transfer_retries;
// Worker threads for parallel partitioned downloads (1..MAX_PARALLEL_DOWNLOAD_THREADS);
// default that seeds each site's parallel_download_threads.
extern int parallel_download_threads;
extern unsigned char cipher_key[32];
extern unsigned char cipher_iv[16];
extern GoogleAppInfo gg_app;
extern bool show_hidden_files;
extern char alldebrid_api_key[64];
extern char realdebrid_api_key[64];
extern char temp_folder[256];
extern std::string ezremote_server_version;
extern bool enable_background_download;
extern bool show_activity_dialog;
// Serve only the web UI; no window, no ImGui. Read at start-up.
extern bool headless_enabled;
extern uint64_t minimum_backgrond_file_size;

namespace CONFIG
{
    void LoadConfig();
    void SaveConfig();
    void SaveSiteConfig(const std::string &site);
    void SaveGlobalConfig();
    void SyncHeadlessModeToServer();
    void SyncClientPortToServer();
    void SaveLocalDirecotry(const std::string &path);
    void SaveFavoriteUrl(int index, char *url);
    void SaveWebSite(const std::string &site);
    void SetClientType(RemoteSettings *settings);
    void SetAccountIdOverride(uint64_t account_id);
}
#endif
