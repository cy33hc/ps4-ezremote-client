#include <stddef.h>
#include <stdint.h>
#include <orbis/Net.h>
#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <stdbool.h>
#include <stdio.h>

#include "daemon.h"
#include "payload_loader.h"
#include "orbis_jbc.h"

// Frees the loader's libc heap ("User Mem") so the daemon can create its own.
void malloc_finalize(void);

typedef struct
{
    unsigned int size;
    uint32_t userId;
} SceShellUIUtilLaunchByUriParam;

static int (*sceShellUIUtilInitialize)(void);
static int (*sceShellUIUtilLaunchByUri)(const char *uri, SceShellUIUtilLaunchByUriParam *param);

static int InitShellUIUtil(void)
{
    static int initialized = 0;
    if (initialized)
        return 0;

    uint32_t handle = sceKernelLoadStartModule("/system/common/lib/libSceShellUIUtil.sprx", 0, NULL, 0, NULL, NULL);
    if (handle == 0)
        return -1;

    sceKernelDlsym(handle, "sceShellUIUtilInitialize", (void **)&sceShellUIUtilInitialize);
    if (sceShellUIUtilInitialize == NULL)
        return -1;

    sceKernelDlsym(handle, "sceShellUIUtilLaunchByUri", (void **)&sceShellUIUtilLaunchByUri);
    if (sceShellUIUtilLaunchByUri == NULL)
        return -1;

    if (sceShellUIUtilInitialize() < 0)
        return -1;

    initialized = 1;
    return 0;
}

static void GetAccountId(char *out, size_t cap)
{
    out[0] = '\0';
    if (sceUserServiceInitialize(NULL) < 0)
        return;

    int user_id = 0;
    uint64_t account_id = 0;
    if (sceUserServiceGetForegroundUser(&user_id) < 0)
        return;
    if (sceUserServiceGetNpAccountId(user_id, &account_id) < 0)
        return;

    snprintf(out, cap, "%llu", (unsigned long long)account_id);
}

static void LaunchWebUi()
{
    if (InitShellUIUtil() < 0)
        return;

    SceShellUIUtilLaunchByUriParam param;
    param.size = sizeof(SceShellUIUtilLaunchByUriParam);

    int32_t user_id = 0;
    sceUserServiceGetForegroundUser(&user_id);
    param.userId = (uint32_t)user_id;

    const char *launch_uri = "pswebbrowser:search?url=http%3A%2F%2F127.0.0.1%3A8080%2Findex.html";
    sceShellUIUtilLaunchByUri(launch_uri, &param);
}

int main(int argc, char *argv[])
{

    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE) < 0)
        return 1;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE) < 0)
        return 1;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0)
        return 1;
    if (sceNetInit() < 0)
        return 1;
    sceNetPoolCreate("ezremote_loader", 1 * 1024 * 1024, 0);

    if (!initialize_jbc())
        return 1;

    char account_id[32];
    GetAccountId(account_id, sizeof(account_id));

    if (StartEzRemoteServer() < 0)
        Notify("Failed to start ezRemote Server");

    if (is_headless_mode())
    {
        // Stop an outdated daemon before updating its files.
        bool update_allowed = true;
        if (daemon_needs_update(EZREMOTE_LOADER_DAEMON_TITLE, EZREMOTE_LOADER_DAEMON_EBOOT))
        {
            update_allowed = stop_daemon();
            if (!update_allowed)
                Notify("Stop the running ezRemote Client first, then relaunch to update the assets");
        }

        if (update_allowed)
        {
            int updated = update_assets(EZREMOTE_LOADER_DAEMON_TITLE, EZREMOTE_LOADER_DAEMON_EBOOT);
            // update_assets() initializes the libc heap when it does work.
            bool heap_used = updated != 0;
            if (updated < 0)
            {
                Notify("Failed to update ezRemote Client browse mode assets");
            }
            else if (updated > 0)
            {
                Notify("ezRemote Client browse mode assets updated");
            }

            // Release the heap before the daemon starts.
            if (heap_used)
                malloc_finalize();
        }

        if (launch_daemon(EZREMOTE_LOADER_DAEMON_TITLE))
        {
            LaunchWebUi();
            terminate_jbc();
            sceSystemServiceLoadExec("exit", NULL);
            return 0;
        }
    }

    const char *args[] = {
        "ezremote_client_nativeui.self",
        "--account-id",
        account_id[0] != '\0' ? account_id : "0",
        NULL
    };
    terminate_jbc();
    sceSystemServiceLoadExec("/app0/daemon/ezremote_client_nativeui.self", args);
    return 0;
}
