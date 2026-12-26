#ifndef EZ_SYSTEM_EVENTS_H
#define EZ_SYSTEM_EVENTS_H

// Reads the SceSystemStateMgrInfo kernel event flag (the Itemzflow daemon approach) and terminates the headless app on rest mode or shutdown.
namespace SystemEvents
{
    // Starts the monitoring thread; no-op if already running or the event flag can't be opened.
    void Start();

    // Stops the monitoring thread and waits for it; no-op if never started.
    void Stop();
}

#endif
