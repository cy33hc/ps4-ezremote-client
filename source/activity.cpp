#include <atomic>
#include <mutex>
#include <pthread.h>
#include <stdint.h>

#include "activity.h"
#include "lang.h"
#include "util.h"

extern int overwrite_type;

namespace
{
    // Finished entries are kept so both UIs can show a short history, but the
    // list must not grow forever.
    const size_t ACTIVITY_MAX_ENTRIES = 50;

    // Speed estimation window: BGFT and file copy advance the counter in
    // large jumps, so the raw delta of a single call is a meaningless burst
    // rate. The window only closes after at least this much time, making
    // every update a true window average.
    const uint64_t SPEED_MIN_WINDOW = 100000; // usec
    // EMA time constant for the window rates.
    const double SPEED_TAU = 1000000.0; // usec

    std::atomic<bool> shutdown_requested{false};

    // Activity owned by the calling thread, set by Guard. The initializers
    // must stay constant: the PS4 SELF builder cannot resolve C++ TLS init
    // symbols, so nothing here may need dynamic TLS initialization.
    thread_local uint64_t tls_activity_current_id = 0;
    thread_local int tls_activity_overwrite_type = -1;

    std::mutex activity_mutex;
    std::vector<Activity> activity_list;
    uint64_t activity_next_id = 1;

    Activity *Find(uint64_t id)
    {
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].id == id)
                return &activity_list[i];
        }
        return nullptr;
    }

    // Caller holds activity_mutex. Stores the new counters and folds the
    // sample into a smoothed speed estimate, so both UIs can show a rate
    // without keeping their own history.
    void ApplyProgress(Activity *activity, uint64_t done, uint64_t total)
    {
        const uint64_t now = Util::GetTick();
        activity->done = done;
        activity->total = total;

        if (activity->last_progress_tick == 0)
        {
            activity->last_progress_tick = now;
            activity->last_progress_done = done;
            return;
        }

        const uint64_t elapsed = now - activity->last_progress_tick;
        // Window not closed yet; keep accumulating into it.
        if (elapsed < SPEED_MIN_WINDOW)
            return;

        // A backwards counter means the worker moved to the next item;
        // re-anchor the window instead of guessing a rate.
        if (done >= activity->last_progress_done)
        {
            const double instant =
                (double) (done - activity->last_progress_done) * 1000000.0 / (double) elapsed;
            const double alpha = (double) elapsed / (SPEED_TAU + (double) elapsed);
            activity->speed = activity->speed == 0 ?
                (uint64_t) instant :
                (uint64_t) (activity->speed * (1.0 - alpha) + instant * alpha);
        }
        activity->last_progress_tick = now;
        activity->last_progress_done = done;
    }
}

namespace Activities
{
    uint64_t CurrentId()
    {
        return tls_activity_current_id;
    }

    void SetCurrentId(uint64_t id)
    {
        tls_activity_current_id = id;
    }

    int CurrentOverwriteType()
    {
        return tls_activity_overwrite_type;
    }

    void SetCurrentOverwriteType(int type)
    {
        tls_activity_overwrite_type = type;
    }

    uint64_t Begin(int kind, int label_id, int origin, int scope)
    {
        return Begin(kind, std::string(lang_strings[label_id]), origin, scope);
    }

    uint64_t Begin(int kind, const std::string &label, int origin, int scope)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);

        // Avoid vector reallocation: the PS4 libc++ move path corrupted the
        // existing entries when a second activity was appended.
        if (activity_list.capacity() < ACTIVITY_MAX_ENTRIES)
            activity_list.reserve(ACTIVITY_MAX_ENTRIES);

        Activity activity;
        activity.id = activity_next_id++;
        activity.kind = kind;
        activity.state = ACTIVITY_RUNNING;
        activity.label = label;
        activity.done = 0;
        activity.total = 0;
        activity.started = Util::GetTick();
        activity.finished = 0;
        activity.cancel = false;
        activity.cancellable = true;
        activity.items_done = 0;
        activity.items_total = 0;
        activity.origin = origin;
        activity.scope = scope;
        activity.speed = 0;
        activity.last_progress_tick = 0;
        activity.last_progress_done = 0;
        activity_list.push_back(activity);

        while (activity_list.size() > ACTIVITY_MAX_ENTRIES)
            activity_list.erase(activity_list.begin());

        return activity.id;
    }

    void Item(uint64_t id, const std::string &item)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity != nullptr)
            activity->item = item;
    }

    void Progress(uint64_t id, uint64_t done, uint64_t total)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity != nullptr && activity->state == ACTIVITY_RUNNING)
            ApplyProgress(activity, done, total);
    }

    void ItemCurrent(const std::string &item)
    {
        if (CurrentId() == 0)
            return;

        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(CurrentId());
        if (activity != nullptr)
            activity->item = item;
    }

    void Message(uint64_t id, const std::string &message)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity != nullptr)
            activity->message = message;
    }

    void MessageCurrent(const std::string &message)
    {
        if (CurrentId() == 0)
            return;

        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(CurrentId());
        if (activity != nullptr)
            activity->message = message;
    }

    void CountCurrent(uint32_t done, uint32_t total)
    {
        if (CurrentId() == 0)
            return;

        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(CurrentId());
        if (activity != nullptr)
        {
            activity->items_done = done;
            activity->items_total = total;
        }
    }

    void ProgressCurrent(uint64_t done, uint64_t total)
    {
        // Prefer the activity owned by this thread, so concurrent operations
        // never report into each other.
        if (CurrentId() != 0)
        {
            Progress(CurrentId(), done, total);
            return;
        }

        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = activity_list.size(); i-- > 0;)
        {
            if (activity_list[i].state == ACTIVITY_RUNNING)
            {
                ApplyProgress(&activity_list[i], done, total);
                return;
            }
        }
    }

    bool CurrentRunning(Activity *out)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = activity_list.size(); i-- > 0;)
        {
            if (activity_list[i].state == ACTIVITY_RUNNING)
            {
                if (out != nullptr)
                    *out = activity_list[i];
                return true;
            }
        }
        return false;
    }

    void Fail(uint64_t id, const std::string &error)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity == nullptr || activity->state != ACTIVITY_RUNNING || activity->cancel)
            return;

        activity->state = ACTIVITY_FAILED;
        activity->finished = Util::GetTick();
        activity->message.clear();
        if (!error.empty())
            activity->item = error;
    }

    void Partial(uint64_t id, const std::string &error)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity == nullptr || activity->state != ACTIVITY_RUNNING || activity->cancel)
            return;

        activity->state = ACTIVITY_PARTIAL;
        activity->finished = Util::GetTick();
        activity->message.clear();
        if (!error.empty())
            activity->item = error;
    }

    void Finish(uint64_t id, int state, const std::string &error)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        Activity *activity = Find(id);
        if (activity == nullptr)
            return;
        // A cancel wins over a late failure from the worker.
        if (activity->state != ACTIVITY_RUNNING &&
            !(state == ACTIVITY_CANCELLED && activity->state == ACTIVITY_FAILED))
            return;

        activity->state = state;
        activity->finished = Util::GetTick();
        // The retry/resume notice belongs to the running phase only.
        activity->message.clear();
        if (!error.empty())
            activity->item = error;
        if (state != ACTIVITY_DONE)
            return;
    }

    std::vector<Activity> Snapshot()
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        return activity_list;
    }

    int ClearFinished()
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        int removed = 0;
        for (size_t i = activity_list.size(); i-- > 0;)
        {
            if (activity_list[i].state != ACTIVITY_RUNNING)
            {
                activity_list.erase(activity_list.begin() + i);
                removed++;
            }
        }
        return removed;
    }

    void SetOverwriteType(int type)
    {
        SetCurrentOverwriteType(type);
    }

    int OverwriteType()
    {
        int type = CurrentOverwriteType();
        return type >= 0 ? type : overwrite_type;
    }

    void SnapshotOverwrite()
    {
        SetCurrentOverwriteType(overwrite_type);
    }

    bool Cancel(uint64_t id)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].id == id && activity_list[i].state == ACTIVITY_RUNNING)
            {
                // A phase that cannot be interrupted refuses the request.
                if (!activity_list[i].cancellable)
                    return false;

                activity_list[i].cancel = true;
                return true;
            }
        }
        return false;
    }

    void SetCancellable(bool cancellable)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].id == CurrentId())
            {
                activity_list[i].cancellable = cancellable;
                return;
            }
        }
    }

    bool IsCancelled(uint64_t id)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].id == id)
                return activity_list[i].cancel;
        }
        return false;
    }

    void Shutdown()
    {
        shutdown_requested = true;
    }

    bool ShutdownRequested()
    {
        return shutdown_requested;
    }

    bool Stopped()
    {
        if (shutdown_requested)
            return true;
        return IsCancelled(CurrentId());
    }

    bool AnyLocalRunning()
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].state == ACTIVITY_RUNNING && activity_list[i].scope == ACTIVITY_LOCAL)
                return true;
        }
        return false;
    }

    bool AnyRemoteRunning()
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].state == ACTIVITY_RUNNING && activity_list[i].scope == ACTIVITY_REMOTE)
                return true;
        }
        return false;
    }

    bool Latest(Activity *out)
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        if (activity_list.empty())
            return false;
        if (out != nullptr)
            *out = activity_list.back();
        return true;
    }

    bool AnyRunning()
    {
        std::lock_guard<std::mutex> lock(activity_mutex);
        for (size_t i = 0; i < activity_list.size(); i++)
        {
            if (activity_list[i].state == ACTIVITY_RUNNING)
                return true;
        }
        return false;
    }

    const char *KindName(int kind)
    {
        // Localised for the console; the web reads the numeric kind and applies
        // its own dictionary, so this never reaches the API as an identifier.
        switch (kind)
        {
        case ACTIVITY_COPY:
            return lang_strings[STR_COPY];
        case ACTIVITY_MOVE:
            return lang_strings[STR_MOVE];
        case ACTIVITY_DELETE:
            return lang_strings[STR_DELETE];
        case ACTIVITY_COMPRESS:
            return lang_strings[STR_COMPRESS];
        case ACTIVITY_EXTRACT:
            return lang_strings[STR_EXTRACT];
        case ACTIVITY_UPLOAD:
            return lang_strings[STR_UPLOAD];
        case ACTIVITY_DOWNLOAD:
            return lang_strings[STR_DOWNLOAD];
        case ACTIVITY_INSTALL:
            return lang_strings[STR_INSTALL];
        default:
            return "Activity";
        }
    }

    const char *OriginName(int origin)
    {
        return origin == ACTIVITY_WEB ? lang_strings[STR_ORIGIN_WEB] : lang_strings[STR_ORIGIN_NATIVE];
    }

    const char *StateName(int state)
    {
        switch (state)
        {
        case ACTIVITY_RUNNING:
            return lang_strings[STR_STATE_RUNNING];
        case ACTIVITY_DONE:
            return lang_strings[STR_STATE_DONE];
        case ACTIVITY_FAILED:
            return lang_strings[STR_STATE_FAILED];
        case ACTIVITY_PARTIAL:
            return lang_strings[STR_STATE_PARTIAL];
        case ACTIVITY_CANCELLED:
            return lang_strings[STR_STATE_CANCELLED];
        default:
            return lang_strings[STR_STATE_FAILED];
        }
    }
}
