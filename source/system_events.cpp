#include <pthread.h>
#include <stdint.h>
#include <unistd.h>
#include <atomic>

#include "system_events.h"
#include "server/http_server.h"
#include "util.h"

// Kernel event flag holding the console power state, maintained by the system; opened by name as the Itemzflow daemon does.
#define SYSTEM_STATE_MGR_EVENT_FLAG "SceSystemStateMgrInfo"
#define SCE_KERNEL_EVF_WAITMODE_OR 0x02

// Console power states read from the event flag; the app terminates on rest mode or shutdown.
enum SystemState
{
    SYSTEM_STATE_INVALID = 0,
    SYSTEM_STATE_INITIALIZING = 10,
    SYSTEM_STATE_SHUTDOWN_ON_GOING = 100,
    SYSTEM_STATE_POWER_SAVING = 200,
    SYSTEM_STATE_SUSPEND_ON_GOING = 300,
    SYSTEM_STATE_MAIN_ON_STANDBY = 500,
    SYSTEM_STATE_WORKING = 1000
};

// Prototype-less in the SDK header; the asm label supplies the real signature (libkernel exports it).
extern "C" int ezKernelOpenEventFlag(void **eventFlag, const char *name) __asm__("sceKernelOpenEventFlag");

// Set by /stop and the event thread; the headless main thread leaves its blocking serve() once set.
extern bool done;

namespace SystemEvents
{
    static std::atomic<bool> g_stop_monitoring{false};
    static std::atomic<bool> g_terminate_requested{false};
    static pthread_t g_thread;
    static bool g_thread_started = false;
    static void *g_state_flag = NULL;

    // Reads the console power state from the event flag, including Itemzflow's standby-bit override.
    static int ReadPowerState()
    {
        uint64_t pattern = 0;
        sceKernelPollEventFlag((OrbisKernelEventFlag)g_state_flag, 0xFFFF, SCE_KERNEL_EVF_WAITMODE_OR, &pattern);

        int state = (int)pattern;
        // Bit 21 marks standby even while the flag reports WORKING.
        if (state == SYSTEM_STATE_WORKING &&
            sceKernelPollEventFlag((OrbisKernelEventFlag)g_state_flag, 0x200000, SCE_KERNEL_EVF_WAITMODE_OR, NULL) == 0)
            state = SYSTEM_STATE_MAIN_ON_STANDBY;

        return state;
    }

    static void RequestTerminate()
    {
        // Fire once: the app is already on its way out.
        if (g_terminate_requested.exchange(true))
            return;

        Util::Notify("ezRemote Client: PS4 is entering rest mode or shutting down; terminating");
        // Same path as /stop: closing the socket returns the headless main thread from its blocking serve().
        HttpServer::Stop();
        done = true;
    }

    static void *SystemEventThread(void *argp)
    {
        while (!g_stop_monitoring)
        {
            int state = ReadPowerState();

            if (state == SYSTEM_STATE_SHUTDOWN_ON_GOING ||
                state == SYSTEM_STATE_SUSPEND_ON_GOING ||
                state == SYSTEM_STATE_MAIN_ON_STANDBY)
            {
                RequestTerminate();
            }

            // Poll every 500ms
            usleep(500000);
        }

        return NULL;
    }

    void Start()
    {
        if (g_thread_started)
            return;

        if (ezKernelOpenEventFlag(&g_state_flag, SYSTEM_STATE_MGR_EVENT_FLAG) != 0)
        {
            g_state_flag = NULL;
            return;
        }

        g_stop_monitoring = false;
        g_terminate_requested = false;
        if (pthread_create(&g_thread, NULL, SystemEventThread, NULL) != 0)
            return;
        g_thread_started = true;
    }

    void Stop()
    {
        if (!g_thread_started)
            return;

        g_stop_monitoring = true;
        pthread_join(g_thread, NULL);
        g_thread_started = false;
    }
}
