#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>
#include <stdarg.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <json-c/json.h>
#include "json_object_ref.h"
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include <minizip/unzip.h>
#include <orbis/SystemService.h>
#include "clients/gdrive.h"
#include "clients/ftpclient.h"
#include "clients/smbclient.h"
#include "clients/webdav.h"
#include "clients/apache.h"
#include "clients/archiveorg.h"
#include "clients/github.h"
#include "clients/myrient.h"
#include "clients/nginx.h"
#include "clients/npxserve.h"
#include "clients/nfsclient.h"
#include "clients/iis.h"
#include "clients/rclone.h"
#include "clients/sftpclient.h"
#include "filehost/filehost.h"
#include "server/http_server.h"
#include "common.h"
#include "fs.h"
#include "config.h"
#include "remote_pool.h"
#include "ui_state.h"
#include "util.h"
#include "activity.h"
#include "lang.h"
#include "actions.h"
#include "installer.h"
#include "payload_loader.h"
#include "system.h"
#include "sfo.h"
#include "zip_util.h"

#include <dbglogger.h>

#define PARALLEL_DOWNLOAD_CHUNK_SIZE (1024 * 1024)
// Sliding window for the ordered-write queue: at most this many chunks may be
// in flight (downloading or queued) at once. Workers run ahead of the writer
// by up to this many chunks, which bounds memory at cap * chunk size while
// still overlapping downloads with disk writes.
#define PARALLEL_DOWNLOAD_QUEUE_CHUNKS (2 * MAX_PARALLEL_DOWNLOAD_THREADS)

// Debug logging for parallel download troubleshooting
#define PARALLEL_DEBUG(fmt, ...) dbglogger_log("[PARALLEL] " fmt, ##__VA_ARGS__)

namespace Actions
{
    // Per-operation inputs handed to worker threads, so a second activity
    // cannot change the destination or selection of a running one.
    struct TransferJob
    {
        std::vector<DirEntry> files;
        std::string target;
    };

    // Per-operation inputs for archive jobs, so two extract/compress
    // operations cannot overwrite each other's destination.
    struct ArchiveJob
    {
        std::vector<DirEntry> files;
        std::string target;
        std::shared_ptr<RemoteClient> client;
    };

    // Worker-thread connection guard. All action helpers read
    // RemotePool::CurrentClient(), so a disconnect cannot invalidate the
    // client while a background operation is running. Workers spawned for a
    // specific transfer carry its site settings, so they connect to that site
    // even when it is not the native UI's active one.
    struct ThreadClient
    {
        std::shared_ptr<RemoteClient> held;

        ThreadClient()
        {
            const RemoteSettings *settings = RemotePool::ThreadSettings();
            if (settings == nullptr)
                settings = remote_settings;

            if (settings != nullptr)
                held = RemotePool::AcquireShared(*settings);
            RemotePool::SetThreadClient(held.get());
        }

        ~ThreadClient()
        {
            RemotePool::SetThreadClient(nullptr);
        }
    };

    // One large file split into 1 MiB chunks. The chunks are fetched by
    // several worker threads and landed on disk by a single writer in order,
    // so a dropped connection only loses the chunk that was in flight.
    struct ParallelJob
    {
        const char *src;
        uint64_t total_size;
        uint64_t num_chunks;
        uint64_t activity_id; // activity the workers report into and watch for cancel
        char error[256];      // first failure reason, for the status message
        int file;             // shared part-file handle, opened by the caller
        int state_file;       // shared progress sidecar handle, -1 when absent
        int retries;          // extra attempts per chunk, from the server profile
        const RemoteSettings *settings; // site the workers connect to
    };

    struct ParallelPendingChunk
    {
        uint64_t index;
        uint64_t size;
        char *data; // malloc'd chunk buffer
        ParallelPendingChunk *next;
    };

    static std::mutex parallel_mutex;
    static uint64_t parallel_progress = 0;
    static std::mutex parallel_queue_mutex;
    static std::condition_variable parallel_queue_cv;
    static ParallelPendingChunk *parallel_queue_head;
    static uint64_t parallel_queue_count;
    static uint64_t parallel_queue_cap;
    static std::atomic<uint64_t> parallel_next_chunk{0};
    static std::atomic<uint64_t> parallel_next_write{0};
    static std::atomic<bool> parallel_abort{false};

    static char parallel_error[256];

    // Workers that started and can still make progress. A worker that cannot
    // get a pooled connection decrements this on its way out; the job aborts
    // only when the count reaches zero (nobody left to download).
    static std::atomic<int> parallel_workers_alive{0};

    // The chunk queue and progress counters above are process-wide, so only
    // one parallel download may run at a time; callers fall back to the
    // single-stream resumable download while one is in flight.
    static std::atomic<bool> parallel_busy{false};

    static int FtpCallback(int64_t xfered, void *arg)
    {
        if (arg != nullptr)
        {
            RemoteClient *client = static_cast<RemoteClient *>(arg);
            client->SetTransferredBytes((uint64_t) xfered);
            Activities::ProgressCurrent(client->TransferredBytes(), client->TotalBytes());
        }
        return 1;
    }

    void RefreshLocalFiles(bool apply_filter)
    {
        // These fill the native file lists; headless has no UI to feed and the
        // web UI lists directories through its own endpoints.
        if (headless_mode)
            return;

        multi_selected_local_files.clear();
        local_files.clear();
        int err;
        if (strlen(local_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = FS::ListDir(local_directory, &err);
            std::string lower_filter = Util::ToLower(local_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || strcmp(it->name, "..") == 0)
                {
                    local_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            local_files = FS::ListDir(local_directory, &err);
        }
        DirEntry::Sort(local_files);
        if (err != 0)
            sprintf(status_message, "%s", lang_strings[STR_FAIL_READ_LOCAL_DIR_MSG]);
    }

    void RefreshRemoteFiles(bool apply_filter)
    {
        // Same as above; the null check also protects callers that run before
        // the console ever connected.
        if (headless_mode || RemotePool::CurrentClient() == nullptr)
            return;

        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        std::string strList;
        multi_selected_remote_files.clear();
        remote_files.clear();
        if (strlen(remote_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = RemotePool::CurrentClient()->ListDir(remote_directory);
            std::string lower_filter = Util::ToLower(remote_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || strcmp(it->name, "..") == 0)
                {
                    remote_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            remote_files = RemotePool::CurrentClient()->ListDir(remote_directory);
        }
        DirEntry::Sort(remote_files);
    }

    void HandleChangeLocalDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (strcmp(entry.name, "..") == 0)
        {
            std::string temp_path = std::string(entry.directory);
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(local_directory, "%s", "/");
                }
                else
                {
                    sprintf(local_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(local_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(local_directory, "%s", entry.path);
        }
        RefreshLocalFiles(false);
        if (strcmp(entry.name, "..") != 0)
        {
            sprintf(local_file_to_select, "%s", local_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleChangeRemoteDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        if (strcmp(entry.name, "..") == 0)
        {
            std::string temp_path = std::string(entry.directory);
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(remote_directory, "%s", "/");
                }
                else
                {
                    sprintf(remote_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(remote_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(remote_directory, "%s", entry.path);
        }
        RefreshRemoteFiles(false);
        if (strcmp(entry.name, "..") != 0)
        {
            sprintf(remote_file_to_select, "%s", remote_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleRefreshLocalFiles()
    {
        int prev_count = local_files.size();
        RefreshLocalFiles(false);
        int new_count = local_files.size();
        if (prev_count != new_count)
        {
            sprintf(local_file_to_select, "%s", local_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleRefreshRemoteFiles()
    {
        if (RemotePool::CurrentClient() != nullptr)
        {
            int prev_count = remote_files.size();
            RefreshRemoteFiles(false);
            int new_count = remote_files.size();
            if (prev_count != new_count)
            {
                sprintf(remote_file_to_select, "%s", remote_files[0].name);
            }
        }
        selected_action = ACTION_NONE;
    }

    void CreateNewLocalFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = FS::GetPath(local_directory, folder);
        FS::MkDirs(path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", folder.c_str());
    }

    void CreateNewRemoteFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = RemotePool::CurrentClient()->GetPath(remote_directory, folder.c_str());
        if (RemotePool::CurrentClient()->Mkdir(path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", folder.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
        }
    }

    void RenameLocalFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(local_directory, new_name);
        FS::Rename(old_path, path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", new_name.c_str());
    }

    void RenameRemoteFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(remote_directory, new_name);
        if (RemotePool::CurrentClient()->Rename(old_path, path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", new_name.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
        }
    }

    void *DeleteSelectedLocalFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(files));
        else
            files.push_back(selected_local_file);

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            Activities::ItemCurrent(it->path);
            FS::RmRecursive(it->path);
        }
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void DeleteSelectedLocalFiles()
    {
        int ret = pthread_create(&bk_activity_thid, NULL, DeleteSelectedLocalFilesThread, NULL);
        if (ret != 0)
        {
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
    }

    void *DeleteSelectedRemotesFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        if (RemotePool::CurrentClient()->Ping())
        {
            std::vector<DirEntry> files;
            if (multi_selected_remote_files.size() > 0)
                std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(files));
            else
                files.push_back(selected_remote_file);

            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                Activities::ItemCurrent(it->path);
                if (it->isDir)
                    RemotePool::CurrentClient()->Rmdir(it->path, true);
                else
                {
                    sprintf(activity_message, "%s %s", lang_strings[STR_DELETING], it->path);
                    if (!RemotePool::CurrentClient()->Delete(it->path))
                    {
                        sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], RemotePool::CurrentClient()->LastResponse());
                    }
                }
            }
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            Disconnect();
        }
        Windows::SetModalMode(false);
        return NULL;
    }

    void DeleteSelectedRemotesFiles()
    {
        int res = pthread_create(&bk_activity_thid, NULL, DeleteSelectedRemotesFilesThread, NULL);
        if (res != 0)
        {
            Windows::SetModalMode(false);
        }
    }

    // Only one overwrite question is shown at a time; the answer belongs to the
    // operation that asked it.
    static std::mutex confirm_mutex;

    // Returns true when the destination may be overwritten. Headless has no
    // dialog to answer, so blocking on confirm_state would freeze the worker
    // for good; skip the file instead of overwriting blindly.
    static bool PromptOverwrite(const char *dest)
    {
        if (headless_mode)
        {
            confirm_state = CONFIRM_NO;
            return false;
        }

        std::lock_guard<std::mutex> lock(confirm_mutex);
        sprintf(confirm_message, "%s %s?", lang_strings[STR_OVERWRITE], dest);
        confirm_kind = CONFIRM_KIND_OVERWRITE;
        confirm_state = CONFIRM_WAIT;
        action_to_take = selected_action;
        while (confirm_state == CONFIRM_WAIT)
        {
            sceKernelUsleep(100000);
        }
        selected_action = action_to_take;
        if (confirm_state == CONFIRM_ALL)
        {
            dont_prompt_overwrite = true;
            Activities::SetOverwriteType(OVERWRITE_ALL);
            confirm_state = CONFIRM_YES;
        }
        else if (confirm_state == CONFIRM_CANCEL)
        {
            Activities::Cancel(Activities::CurrentId());
            confirm_state = CONFIRM_NO;
        }
        return confirm_state == CONFIRM_YES;
    }

    static std::string PartialPath(const std::string &path)
    {
        return path + ".part";
    }

    static void SetRetryMessage(int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        Activities::MessageCurrent(message);
    }

    static void SetResumeMessage(uint64_t downloaded)
    {
        char message[256];
        if (downloaded >= 1024ull * 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f GB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0 * 1024.0));
        else if (downloaded >= 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f MB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0));
        else if (downloaded >= 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f KB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / 1024.0);
        else
            snprintf(message, sizeof(message), "%s (%llu B)", lang_strings[STR_RESUMING_DOWNLOAD], (unsigned long long)downloaded);
        Activities::MessageCurrent(message);
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    // Reads RemotePool::CurrentClient(); `settings` supplies the retry count,
    // defaulting to the native active site's profile.
    int DownloadFileResumable(const char *src, const char *dest, uint64_t total_size,
                              const RemoteSettings *settings)
    {
        RemoteClient *client = RemotePool::CurrentClient();
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        const RemoteSettings *cfg = settings != nullptr ? settings : remote_settings;
        const int retries = cfg->transfer_retries;
        int attempts = retries + 1;

        int64_t existing_part = FS::GetSize(part);
        if (existing_part > 0 && (uint64_t)existing_part < total_size)
            SetResumeMessage((uint64_t)existing_part);
        else
            Activities::MessageCurrent("");

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            int64_t existing = FS::GetSize(part);
            uint64_t offset = existing > 0 ? (uint64_t)existing : 0;
            if (offset > total_size)
            {
                // The remote size changed or an earlier server ignored the
                // range request. Start over rather than keep bad data.
                FS::Rm(part);
                offset = 0;
            }

            if (offset == total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            FS::MkDirs(dest_path, true);
            client->Get(part, src, offset);
            int64_t after = FS::GetSize(part);
            if (after == (int64_t)total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, retries);
                sceKernelUsleep(1000000);
            }
        }

        return 0;
    }

    static void ParallelJobError(ParallelJob *job, const char *fmt, ...)
    {
        parallel_mutex.lock();
        if (job->error[0] == '\0')
        {
            va_list args;
            va_start(args, fmt);
            vsnprintf(job->error, sizeof(job->error), fmt, args);
            va_end(args);
        }
        parallel_mutex.unlock();
    }

    // Stops the pipeline and wakes every thread waiting on the queue.
    static void ParallelStop()
    {
        parallel_abort = true;
        parallel_queue_mutex.lock();
        parallel_queue_cv.notify_all();
        parallel_queue_mutex.unlock();
    }

    // Adds the finished chunk to the job total and reports it to the activity
    // the job belongs to, so the progress bar and speed estimate cover the
    // whole file instead of one worker's chunk counter.
    static void ParallelProgressAdd(ParallelJob *job, uint64_t bytes)
    {
        parallel_mutex.lock();
        parallel_progress += bytes;
        uint64_t done = parallel_progress;
        parallel_mutex.unlock();
        Activities::Progress(job->activity_id, done, job->total_size);
    }

    static void ParallelSetRetryMessage(ParallelJob *job, int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        Activities::Message(job->activity_id, message);
    }

    // FTP data connections fire the client's transfer callback every
    // callback-bytes block, which would overwrite the aggregated parallel
    // progress with this worker's per-chunk counter. Silence the callback
    // while the worker holds its pooled client and restore it before the
    // client is released back to the pool.
    struct FtpXferCallbackGuard
    {
        FtpClient *client;
        FtpCallbackXfer saved;

        FtpXferCallbackGuard(RemoteClient *remote)
            : client(nullptr), saved(nullptr)
        {
            if (remote != nullptr && remote->clientType() == CLIENT_TYPE_FTP)
            {
                client = (FtpClient *)remote;
                saved = client->GetCallbackXferFunction();
                client->SetCallbackXferFunction(nullptr);
            }
        }

        ~FtpXferCallbackGuard()
        {
            if (client != nullptr)
                client->SetCallbackXferFunction(saved);
        }
    };

    // Producer: claims chunks out of order, downloads them, and publishes each
    // finished chunk to the ordered-write queue. Publishing never waits for
    // the writer - the assignment window guarantees room - so a worker only
    // ever pauses while the writer is that far behind, and it claims the next
    // chunk immediately otherwise.
    static void *ParallelChunkThread(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        // Report into and watch the activity that owns the job, so a cancel
        // from either UI reaches this thread and progress lands on the right
        // entry.
        PARALLEL_DEBUG("Worker thread starting (activity=%llu)", (unsigned long long)job->activity_id);
        Activities::SetCurrentId(job->activity_id);

        // The worker belongs to this job's site, which is not necessarily the
        // native UI's active one; ThreadClient picks the connection up from it.
        RemotePool::SetThreadSettings(job->settings);
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            PARALLEL_DEBUG("Worker thread failed to acquire connection");
            // A worker that cannot get a connection only costs throughput:
            // the surviving workers claim every remaining chunk between them.
            // Abort the job only when no worker is left to make progress.
            if (parallel_workers_alive.fetch_sub(1) == 1)
            {
                ParallelJobError(job, "no connection available for a worker");
                ParallelStop();
            }
            return NULL;
        }

        RemoteClient *client = RemotePool::CurrentClient();
        PARALLEL_DEBUG("Worker thread acquired connection");

        // Declared after thread_client so the callback is restored before the
        // pooled client is released back to the pool.
        FtpXferCallbackGuard xfercb_guard(client);

        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
        const int attempts = job->retries + 1;
        char *buffer = nullptr; // allocated per chunk; handed to the queue when published

        while (!Activities::Stopped() && !parallel_abort)
        {
            if (buffer == nullptr)
            {
                buffer = (char *)malloc(chunk_size);
                if (buffer == nullptr)
                {
                    ParallelJobError(job, "worker out of memory (chunk %lluKiB)",
                                     (unsigned long long)(chunk_size / 1024));
                    ParallelStop();
                    break;
                }
            }

            uint64_t index;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                // Sliding window: never claim more chunks than the writer can
                // still absorb, so publishing a downloaded chunk never waits.
                while (!parallel_abort && !Activities::Stopped() &&
                       parallel_next_chunk.load() - parallel_next_write.load() >= parallel_queue_cap)
                    parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

                if (parallel_abort || Activities::Stopped())
                    break;

                index = parallel_next_chunk.fetch_add(1);
            }

            if (index >= job->num_chunks)
                break;

            uint64_t offset = index * chunk_size;
            uint64_t to_read = MIN(chunk_size, job->total_size - offset);

            bool downloaded = false;
            for (int attempt = 0; attempt < attempts; attempt++)
            {
                if (Activities::Stopped() || parallel_abort)
                    break;

                struct timespec start_ts;
                clock_gettime(CLOCK_MONOTONIC, &start_ts);
                PARALLEL_DEBUG("Worker downloading chunk %llu (offset=%llu, size=%llu)", 
                               (unsigned long long)index, (unsigned long long)offset, (unsigned long long)to_read);
                if (client->GetRange(job->src, buffer, to_read, offset) == 1)
                {
                    struct timespec end_ts;
                    clock_gettime(CLOCK_MONOTONIC, &end_ts);
                    uint64_t duration_us = (end_ts.tv_sec - start_ts.tv_sec) * 1000000 + 
                                           (end_ts.tv_nsec - start_ts.tv_nsec) / 1000;
                    PARALLEL_DEBUG("Chunk %llu completed in %llu us (%llu KB/s)", 
                                   (unsigned long long)index, 
                                   (unsigned long long)duration_us,
                                   (unsigned long long)((to_read * 1000000) / (duration_us > 0 ? duration_us : 1) / 1024));
                    downloaded = true;
                    break;
                }

                ParallelJobError(job, "chunk %llu at %llu: %s",
                                 (unsigned long long)index, (unsigned long long)offset, client->LastResponse());
                PARALLEL_DEBUG("Chunk %llu attempt %d failed: %s", 
                               (unsigned long long)index, attempt + 1, client->LastResponse());
                if (attempt + 1 < attempts)
                {
                    ParallelSetRetryMessage(job, attempt + 1, job->retries);
                    sceKernelUsleep(1000000);
                }
            }

            if (!downloaded)
            {
                PARALLEL_DEBUG("Worker aborting after chunk %llu failure", (unsigned long long)index);
                ParallelStop(); // in-order writes: a missing chunk cannot be skipped
                break;
            }

            ParallelProgressAdd(job, to_read);

            // Publish the chunk to the ordered-write queue. The window
            // guarantee means there is always room, so this never blocks on
            // the writer; the worker then claims the next chunk right away.
            bool published = false;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                if (!parallel_abort && !Activities::Stopped())
                {
                    PARALLEL_DEBUG("Worker publishing chunk %llu to queue", (unsigned long long)index);
                    ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
                    if (node != nullptr)
                    {
                        node->index = index;
                        node->size = to_read;
                        node->data = buffer;

                        // Keep the queue sorted by index so the writer can
                        // always pop the next chunk to land.
                        ParallelPendingChunk **link = &parallel_queue_head;
                        while (*link != nullptr && (*link)->index < index)
                            link = &(*link)->next;
                        node->next = *link;
                        *link = node;
                        parallel_queue_count++;

                        buffer = nullptr; // the queue owns the chunk now
                        published = true;
                        parallel_queue_cv.notify_all();
                    }
                }
            }

            if (!published)
            {
                if (parallel_abort || Activities::Stopped())
                    break; // chunk dropped; the writer frees the queue

                ParallelJobError(job, "worker out of memory (queue node)");
                ParallelStop();
                break;
            }
        }

        PARALLEL_DEBUG("Worker thread finished");
        free(buffer); // non-null only when the chunk never reached the queue
        return NULL;
    }

    // Consumer: lands the queued chunks strictly in order. It blocks on the
    // queue until the next chunk to write has been published, then writes it
    // without holding the lock, so downloads keep flowing while the disk is
    // busy and the download threads are never held up by write ordering.
    static void *ParallelWriterThread(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        Activities::SetCurrentId(job->activity_id);
        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;

        while (!Activities::Stopped() && !parallel_abort)
        {
            ParallelPendingChunk *node = nullptr;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                while (!parallel_abort && !Activities::Stopped() &&
                       parallel_next_write.load() < job->num_chunks &&
                       (parallel_queue_head == nullptr ||
                        parallel_queue_head->index > parallel_next_write.load()))
                    parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

                if (parallel_abort || Activities::Stopped() || parallel_next_write.load() >= job->num_chunks)
                    break;

                // The list is sorted and nothing below next_write is ever
                // queued, so the head is exactly the chunk being waited for.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                parallel_queue_count--;
            }

            uint64_t index = node->index;
            uint64_t offset = index * chunk_size;

            int wrote = (FS::Seek(job->file, offset) >= 0)
                            ? FS::Write(job->file, node->data, (uint32_t)node->size)
                            : -1;

            if (wrote != (int)node->size)
            {
                ParallelJobError(job, "chunk %llu at %llu: write failed: %s",
                                 (unsigned long long)index, (unsigned long long)offset, strerror(errno));
                free(node->data);
                free(node);
                ParallelStop();
                break;
            }

            if (job->state_file >= 0)
            {
                uint64_t completed = index + 1;
                FS::Seek(job->state_file, 0);
                FS::Write(job->state_file, &completed, sizeof(completed));
            }

            free(node->data);
            free(node);

            parallel_next_write.store(index + 1);

            // The write window just moved: workers paused for room can claim
            // more chunks.
            parallel_queue_mutex.lock();
            parallel_queue_cv.notify_all();
            parallel_queue_mutex.unlock();
        }

        // Drop anything still queued so no chunk buffer leaks (abort/stop
        // paths; on a clean finish the queue is already empty).
        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            ParallelPendingChunk *node = parallel_queue_head;
            while (node != nullptr)
            {
                ParallelPendingChunk *next = node->next;
                free(node->data);
                free(node);
                node = next;
            }
            parallel_queue_head = nullptr;
            parallel_queue_count = 0;
        }

        return NULL;
    }

    // Downloads a large file as 1 MiB chunks across several connections. Each
    // finished chunk lands in "<dest>.part" strictly in order and a sidecar
    // state file records how many chunks have landed, so an interrupted
    // download resumes from the first missing chunk on the next run.
    // Reads RemotePool::CurrentClient(); `settings` supplies the thread count
    // and retry count, defaulting to the native active site's profile.
    static int DownloadFileParallelImpl(const char *src, const char *dest, uint64_t total_size,
                                        const RemoteSettings *settings)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state = part + ".state";
        parallel_error[0] = '\0';

        const RemoteSettings *cfg = settings != nullptr ? settings : remote_settings;
        int num_threads = cfg->parallel_download_threads;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;

        const uint64_t chunk_size = PARALLEL_DOWNLOAD_CHUNK_SIZE;
        uint64_t num_chunks = (total_size + chunk_size - 1) / chunk_size;

        PARALLEL_DEBUG("Starting parallel download: %d threads, %llu chunks of %dKiB, total=%llu bytes",
                       num_threads, (unsigned long long)num_chunks, 
                       (int)(PARALLEL_DOWNLOAD_CHUNK_SIZE / 1024), (unsigned long long)total_size);

        FS::MkDirs(dest_path, true);

        uint64_t start_chunk = 0;
        bool resume = false;
        if (FS::GetSize(state) == (int64_t)sizeof(uint64_t))
        {
            int f = FS::OpenRead(state);
            if (f >= 0)
            {
                uint64_t completed = 0;
                if (FS::Read(f, &completed, sizeof(completed)) == (int)sizeof(completed) &&
                    completed <= num_chunks &&
                    FS::GetSize(part) == (int64_t)MIN(completed * chunk_size, total_size))
                {
                    resume = true;
                    start_chunk = completed;
                }
                FS::Close(f);
            }
        }

        int part_file = -1;
        if (resume)
        {
            part_file = FS::OpenUpdate(part);
            if (part_file < 0)
            {
                // A leftover file that cannot even be opened is discarded
                // and the download starts over.
                FS::Rm(state);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            FS::Rm(state);
            FS::Rm(part);

            // No pre-allocation pass: the part file starts empty and grows
            // chunk by chunk as the writer lands the chunks, in order.
            part_file = FS::Create(part);
            if (part_file < 0)
            {
                // The filesystem would not hold a new file. Fall back to
                // the single-stream resumable download.
                return DownloadFileResumable(src, dest, total_size, settings);
            }

            // Write the zeroed state file.
            int f = FS::Create(state);
            if (f >= 0)
            {
                uint64_t zero = 0;
                FS::Write(f, &zero, sizeof(zero));
                FS::Close(f);
            }
        }

        if (part_file < 0)
        {
            snprintf(parallel_error, sizeof(parallel_error), "cannot open part file: %s", strerror(errno));
            return 0;
        }

        int state_file = FS::OpenUpdate(state);

        uint64_t already = MIN(start_chunk * chunk_size, total_size);

        if (start_chunk > 0)
            SetResumeMessage(already);
        else
            Activities::MessageCurrent("");

        parallel_mutex.lock();
        parallel_progress = already;
        parallel_mutex.unlock();

        parallel_next_chunk = start_chunk;
        parallel_next_write = start_chunk;
        parallel_abort = false;
        parallel_workers_alive.store(0);

        parallel_queue_head = nullptr;
        parallel_queue_count = 0;
        parallel_queue_cap = PARALLEL_DOWNLOAD_QUEUE_CHUNKS;

        ParallelJob job;
        job.src = src;
        job.total_size = total_size;
        job.num_chunks = num_chunks;
        job.activity_id = Activities::CurrentId();
        job.error[0] = '\0';
        job.file = part_file;
        job.state_file = state_file;
        job.retries = cfg->transfer_retries;
        job.settings = cfg;

        // One writer lands the queued chunks in order; the workers claim and
        // fetch chunks out of order and publish them to the queue. A worker
        // that fails to start only costs throughput: the surviving workers
        // claim every remaining chunk between them.
        pthread_t writer_thread;
        bool writer_ok = (pthread_create(&writer_thread, NULL, ParallelWriterThread, &job) == 0);

        if (!writer_ok)
        {
            // Without the writer nothing can be landed in order. Fall back to
            // the single-stream resumable download; the part file, if any,
            // stays for that path to resume from, while the state file only
            // describes the parallel layout and is dropped.
            FS::Close(part_file);
            if (state_file >= 0)
                FS::Close(state_file);
            FS::Rm(state);
            return DownloadFileResumable(src, dest, total_size, settings);
        }

        pthread_t thread_ids[MAX_PARALLEL_DOWNLOAD_THREADS];
        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            // Claim the worker slot before the thread can run, so a worker
            // that fails to acquire a connection is accounted for even if it
            // wins the race against the next iteration.
            parallel_workers_alive.fetch_add(1);
            if (pthread_create(&thread_ids[(size_t)num_workers], NULL, ParallelChunkThread, &job) != 0)
            {
                parallel_workers_alive.fetch_sub(1);
                continue;
            }
            num_workers++;
        }

        // Workers stop once every chunk has been claimed or the job aborts;
        // the writer stops once every chunk has landed or the job aborts.
        for (int i = 0; i < num_workers; i++)
            pthread_join(thread_ids[(size_t)i], NULL);
        pthread_join(writer_thread, NULL);

        FS::Close(part_file);
        if (state_file >= 0)
            FS::Close(state_file);

        bool all_done = (parallel_next_write.load() == num_chunks) && !Activities::Stopped();

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state);
            Activities::MessageCurrent("");
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first chunk that is missing.
        if (job.error[0] != '\0')
            snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);
        return 0;
    }

    // True while a parallel download owns the shared chunk machinery, so a
    // second caller knows to fall back to the single-stream resumable path.
    bool ParallelDownloadBusy()
    {
        return parallel_busy.load();
    }

    // Public entry point: claims the shared chunk machinery for the duration of
    // the download. Returns -1 when another parallel download is already
    // running, leaving the caller to choose a different strategy.
    int DownloadFileParallel(const char *src, const char *dest, uint64_t total_size,
                             const RemoteSettings *settings)
    {
        bool expected = false;
        if (!parallel_busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return -1;

        int ret = DownloadFileParallelImpl(src, dest, total_size, settings);
        parallel_busy.store(false, std::memory_order_release);
        return ret;
    }

    // Uploads through "<dest>.part" and resumes from the remote temporary
    // file's current size when the client supports offset writes. The partial
    // remote file is kept on failure.
    // Reads RemotePool::CurrentClient(); `settings` supplies the retry count,
    // defaulting to the native active site's profile.
    int UploadFileResumable(const char *src, const char *dest, uint64_t total_size,
                            const RemoteSettings *settings)
    {
        RemoteClient *client = RemotePool::CurrentClient();
        std::string part = PartialPath(dest);
        const RemoteSettings *cfg = settings != nullptr ? settings : remote_settings;
        const int retries = cfg->transfer_retries;
        int attempts = retries + 1;
        Activities::MessageCurrent("");

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            uint64_t remote_size = 0;
            uint64_t offset = client->Size(part, &remote_size) ? remote_size : 0;
            if (offset > total_size)
            {
                client->Delete(part);
                offset = 0;
            }

            if (offset < total_size)
            {
                int ret = client->Put(src, part, offset);
                if (ret < 0)
                {
                    // The client rejected resuming (e.g. WebDAV PATCH is not
                    // supported). Do not retry the same unsupported operation.
                    Activities::MessageCurrent("");
                    return 0;
                }

                uint64_t after = 0;
                bool after_ok = client->Size(part, &after);
                if ((after_ok && after == total_size) || (ret && !after_ok))
                    offset = total_size;
            }

            if (offset == total_size)
            {
                if (client->Rename(part, dest))
                {
                    Activities::MessageCurrent("");
                    return 1;
                }
                // Some servers refuse to replace an existing destination.
                // Only remove it when the rename actually needs that.
                if (client->FileExists(dest))
                {
                    client->Delete(dest);
                    if (client->Rename(part, dest))
                    {
                        Activities::MessageCurrent("");
                        return 1;
                    }
                }
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, retries);
                sceKernelUsleep(1000000);
            }
        }

        return 0;
    }

    int UploadFile(const char *src, const char *dest)
    {
        if (Activities::Stopped())
            return 0;
        Activities::ItemCurrent(src);
        Activities::MessageCurrent("");
        int ret;
        if (!RemotePool::CurrentClient()->Ping())
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }

        int64_t upload_size = FS::GetSize(src);
        if (upload_size > 0)
            RemotePool::CurrentClient()->SetTotalBytes((uint64_t) upload_size);

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            int64_t local_size = FS::GetSize(src);
            if (local_size > (int64_t)resume_file_size &&
                RemotePool::CurrentClient()->SupportsResumeUpload(dest))
                return UploadFileResumable(src, dest, (uint64_t)local_size);

            return RemotePool::CurrentClient()->Put(src, dest);
        }

        sceSystemServicePowerTick();
        return 1;
    }

    int Upload(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                        continue;

                    RemotePool::CurrentClient()->Mkdir(new_path);
                    ret = Upload(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], entries[i].path);
                    RemotePool::CurrentClient()->SetTotalBytes(entries[i].file_size);
                    RemotePool::CurrentClient()->ResetTransferredBytes();
                    ret = UploadFile(entries[i].path, new_path);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], src.name);
            RemotePool::CurrentClient()->SetTotalBytes(src.file_size);
            ret = UploadFile(src.path, new_path);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *UploadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_UPLOAD, STR_UPLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
                Upload(*it, new_dir);
            }
            else
            {
                Upload(*it, target.c_str());
            }
        }
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void UploadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = remote_directory;

        int res = pthread_create(&bk_activity_thid, NULL, UploadFilesThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
    }

    int BackgroundDownload(const char *src, const char *dest, uint64_t file_size)
    {
        uint64_t id = Util::GetTick();
        json_object *params = json_object_new_object();
        JsonObjectRef params_ref(params);
        std::string _src = std::string(src);

        json_object_object_add(params, "type", json_object_new_int(remote_settings->type));
        json_object_object_add(params, "dest_path", json_object_new_string(dest));
        json_object_object_add(params, "size", json_object_new_uint64(file_size));
        json_object_object_add(params, "id", json_object_new_uint64(id));

        if (remote_settings->type == CLIENT_TYPE_GOOGLE)
        {
            json_object_object_add(params, "username", json_object_new_string(gg_app.client_id));
        }
        else
        {
            json_object_object_add(params, "username", json_object_new_string(remote_settings->username));
        }

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
        {
            GithubClient *tmp_client = (GithubClient*) RemotePool::CurrentClient();
            _src = tmp_client->GetRedirectUrl(src);
        }
        else if (remote_settings->type == CLIENT_TYPE_GOOGLE)
        {
            GDriveClient *tmp_client = (GDriveClient*) RemotePool::CurrentClient();
            _src = tmp_client->GetDownloadUrl(src);
        }
        json_object_object_add(params, "src_path", json_object_new_string(_src.c_str()));

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
		{
			json_object_object_add(params, "url", json_object_new_string("https://release-assets.githubusercontent.com"));
		}
		else if (remote_settings->type == CLIENT_TYPE_GOOGLE)
		{
			json_object_object_add(params, "url", json_object_new_string(GOOGLE_API_URL));
		}
		else
		{
			json_object_object_add(params, "url", json_object_new_string(remote_settings->server));
		}

		if (remote_settings->type == CLIENT_TYPE_GOOGLE && (RemotePool::CurrentClient() != nullptr && RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_GOOGLE))
		{
			GDriveClient* tmp_client = (GDriveClient*) RemotePool::CurrentClient();
			json_object_object_add(params, "password", json_object_new_string(gg_app.client_secret));
			json_object_object_add(params, "refresh_token", json_object_new_string(remote_settings->gg_account.refresh_token));
		}
		else
		{
			json_object_object_add(params, "password", json_object_new_string(remote_settings->password));
		}

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER)
        {
            json_object_object_add(params, "http_server_type", json_object_new_string(remote_settings->http_server_type));
        }

        const char *params_str = json_object_to_json_string(params);

        httplib::Client tmp_client = httplib::Client("http://127.0.0.1:" + std::to_string(http_int_server_port));
        if (auto res = tmp_client.Post("/download_url", params_str, strlen(params_str), "application/json"))
        {
            if (HTTP_SUCCESS(res->status))
            {
                Util::Notify("%s queued for download", src);
                return 1;
            }
            else
            {
                Util::Notify("Failed to queue %s for download in background", src);
                return 0;
            }
        }

        return 0;
    }

    int DownloadFile(const char *src, const char *dest)
    {
        if (Activities::Stopped())
            return 0;
        Activities::ItemCurrent(src);
        Activities::MessageCurrent("");
        parallel_error[0] = '\0';
        RemotePool::CurrentClient()->ResetTransferredBytes();
        uint64_t total_size = 0;
        if (!RemotePool::CurrentClient()->Size(src, &total_size))
        {
            RemotePool::CurrentClient()->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }
        RemotePool::CurrentClient()->SetTotalBytes(total_size);

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            if (enable_background_download && RemotePool::CurrentClient()->TotalBytes() > minimum_backgrond_file_size)
            {
                return BackgroundDownload(src, dest, RemotePool::CurrentClient()->TotalBytes());
            }
            if (total_size > (uint64_t)resume_file_size && total_size > 0 &&
                RemotePool::CurrentClient()->SupportsRange(src))
            {
                // The chunk machinery is process-wide; while another parallel
                // download owns it, use the single-stream resumable path.
                if (remote_settings->parallel_download_threads > 1 && !ParallelDownloadBusy())
                {
                    int ret = DownloadFileParallel(src, dest, total_size);
                    if (ret != -1)
                        return ret;
                    // The machinery was claimed in the meantime.
                }
                return DownloadFileResumable(src, dest, total_size);
            }
            return RemotePool::CurrentClient()->Get(dest, src);
        }

        sceSystemServicePowerTick();
        return 1;
    }

    int Download(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                        continue;

                    FS::MkDirs(new_path);
                    ret = Download(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    Activities::ItemCurrent(entries[i].path);
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], entries[i].path);
                    ret = DownloadFile(entries[i].path, new_path);
                    if (ret <= 0)
                    {
                        if (parallel_error[0] != '\0')
                            snprintf(status_message, sizeof(status_message), "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path, parallel_error);
                        else
                            sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            Activities::ItemCurrent(src.path);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], src.path);
            ret = DownloadFile(src.path, new_path);
            if (ret <= 0)
            {
                free(new_path);
                if (parallel_error[0] != '\0')
                    snprintf(status_message, sizeof(status_message), "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path, parallel_error);
                else
                    sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *DownloadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_DOWNLOAD, STR_DOWNLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            Activities::ItemCurrent(it->path);
            if (it->isDir)
            {
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
                Download(*it, new_dir);
            }
            else
            {
                Download(*it, target.c_str());
            }
        }
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void DownloadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_remote_file);
        job->target = local_directory;
        int res = pthread_create(&bk_activity_thid, NULL, DownloadFilesThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
    }

    static void CollectRemoteInstallFiles(RemoteClient *client, const DirEntry &entry,
                                          std::vector<DirEntry> *out, int depth = 0);

    void *InstallRemotePkgsThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        int failed = 0;
        int success = 0;
        int skipped = 0;

        std::vector<DirEntry> selected;
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(selected));
        else
            selected.push_back(selected_remote_file);

        std::vector<DirEntry> files;
        for (size_t i = 0; i < selected.size(); i++)
            CollectRemoteInstallFiles(RemotePool::CurrentClient(), selected[i], &files);

        for (size_t index = 0; index < files.size(); index++)
        {
            DirEntry &file = files[index];
            if (Activities::Stopped())
                break;
            Activities::CountCurrent((uint32_t)(index + 1), (uint32_t) files.size());
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], file.name);

            if (!file.isDir)
            {
                std::string path = std::string(file.path);
                path = Util::ToLower(path);
                if (path.size() > 4 && path.substr(path.size() - 4) == ".pkg")
                {
                    pkg_header header;
                    memset(&header, 0, sizeof(header));

                    if (RemotePool::CurrentClient()->Head(file.path, (void *)&header, sizeof(header)) == 0)
                        failed++;
                    else
                    {
                        if (BE32(header.pkg_magic) == PKG_MAGIC)
                        {
                            Activities::ItemCurrent(file.path);
                            if (!remote_settings->enable_rpi)
                            {
                                if (DownloadAndInstallPkg(file.path, &header) == 0)
                                    failed++;
                                else
                                    success++;
                            }
                            else
                            {
                                bool can_install_via_rpi = INSTALLER::CanInstallViaRPI(file.path, &header);
                                if (!can_install_via_rpi)
                                {
                                    if (DownloadAndInstallPkg(file.path, &header) == 0)
                                        failed++;
                                    else
                                        success++;
                                }
                                else
                                {
                                    if (remote_settings->enable_disk_cache)
                                    {
                                        SplitPkgInstallData *install_data = (SplitPkgInstallData*) malloc(sizeof(SplitPkgInstallData));
                                        memset(install_data, 0, sizeof(SplitPkgInstallData));

                                        OrbisTick tick;
                                        sceRtcGetCurrentTick(&tick);
                                        std::string install_pkg_path = std::string(temp_folder) + "/" + std::to_string(tick.mytick) + ".pkg";
                                        SplitFile *sp = new SplitFile(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE/2, INSTALL_ARCHIVE_PKG_WRITE_THROTTLE_DISTANCE);

                                        install_data->split_file = sp;
                                        install_data->remote_client = INSTALLER::GetRemoteClient(remote_settings);
                                        if (install_data->remote_client == nullptr)
                                        {
                                            /* No usable client for this site: fail instead of
                                             * handing a NULL client to the download thread */
                                            sprintf(status_message, "%s %s", lang_strings[STR_INSTALL_FAILED], file.name);
                                            delete sp;
                                            free(install_data);
                                            failed++;
                                        }
                                        else
                                        {
                                            install_data->path = file.path;
                                            RemotePool::CurrentClient()->Size(file.path, &install_data->size);
                                            install_data->stop_write_thread = false;
                                            /* The Google Drive client is shared with the UI, the
                                             * download thread must not delete it */
                                            install_data->delete_client = (install_data->remote_client != RemotePool::CurrentClient());

                                            int ret = pthread_create(&install_data->thread, NULL, DownloadSplitPkg, install_data);

                                            if (INSTALLER::InstallSplitPkg(file.path, install_data, false) == 0)
                                                failed++;
                                            else
                                                success++;
                                        }
                                    }
                                    else
                                    {
                                        uint64_t file_size;
                                        RemotePool::CurrentClient()->Size(file.path, &file_size);
                                        std::string url = INSTALLER::getRemoteUrl(file.path, file_size, true);
                                        std::string title = INSTALLER::GetRemotePkgTitle(RemotePool::CurrentClient(), file.path, &header);
                                        if (INSTALLER::InstallRemotePkg(url, &header, title) == 0)
                                            failed++;
                                        else
                                            success++;

                                        if (index + 1 < files.size())
                                        {
                                            sleep(1);
                                        }
                                    }
                                }
                            }
                        }
                        else
                            skipped++;
                    }
                }
                else if (Util::EndsWith(path,".zip") || Util::EndsWith(path,".rar") || Util::EndsWith(path,".7z") ||
                        Util::EndsWith(path,".tar.xz") || Util::EndsWith(path,".tar.gz"))
                {
                    ArchiveEntry *entry = ZipUtil::GetPackageEntry(file.path, RemotePool::CurrentClient());
                    if (entry != nullptr)
                    {
                        while (entry != nullptr)
                        {
                            Activities::ItemCurrent(entry->filename);
                            snprintf(activity_message, 1023, "%s %s", lang_strings[STR_INSTALLING], entry->filename.c_str());

                            ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) malloc(sizeof(ArchivePkgInstallData));
                            memset(install_data, 0, sizeof(ArchivePkgInstallData));

                            std::string install_pkg_path = std::string(temp_folder) + "/" + entry->filename;
                            SplitFile *sp = new SplitFile(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE, INSTALL_ARCHIVE_PKG_WRITE_THROTTLE_DISTANCE);
                            
                            install_data->archive_entry = entry;
                            install_data->split_file = sp;
                            install_data->stop_write_thread = false;

                            int res = pthread_create(&install_data->thread, NULL, ExtractArchivePkg, install_data);

                            INSTALLER::InstallArchivePkg(entry->filename, install_data);

                            ArchiveEntry *previos = entry;
                            entry = ZipUtil::GetNextPackageEntry(entry);
                            free(previos);
                        }
                        success++;
                    }
                    else
                        skipped++;
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);
        }
    finish:
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        return NULL;
    }

    void InstallRemotePkgs()
    {
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, InstallRemotePkgsThread, NULL);
        if (res != 0)
        {
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractArchivePkg(void *argp)
    {
        ssize_t len;
        char *buffer = (char*) malloc(ARCHIVE_TRANSFER_SIZE);
        if (buffer == nullptr)
        {
            sprintf(status_message, "archive install buffer allocation failed");
            return NULL;
        }

        ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) argp;
        SplitFile *sp = install_data->split_file;

        /* loop over file contents and write to fd */
        sp->Open();
        while (!install_data->stop_write_thread)
        {
            len = archive_read_data(install_data->archive_entry->archive, buffer, ARCHIVE_TRANSFER_SIZE);

            if (len == 0)
                break;

            if (len < 0)
            {
                sprintf(status_message, "error archive_read_data('%s')", install_data->archive_entry->filename.c_str());
                break;
            }

            if (sp->Write(buffer, len) != len)
            {
                sprintf(status_message, "error write('%s')", install_data->archive_entry->filename.c_str());
                break;;
            }
        }

        sp->Close();
        free(buffer);
        return NULL;
    }

    void *DownloadSplitPkg(void *argp)
    {
        SplitPkgInstallData *install_data = (SplitPkgInstallData*) argp;
        SplitFile *sp = install_data->split_file;

        /* loop over file contents and write to fd */
        sp->Open();
        install_data->remote_client->Get(sp, install_data->path);
        sp->Close();
        return NULL;
    }

    static bool IsInstallableLocalFile(const std::string &path)
    {
        std::string lower = Util::ToLower(path);
        return Util::EndsWith(lower, ".pkg") ||
               Util::EndsWith(lower, ".zip") ||
               Util::EndsWith(lower, ".rar") ||
               Util::EndsWith(lower, ".7z") ||
               Util::EndsWith(lower, ".tar.xz") ||
               Util::EndsWith(lower, ".tar.gz") ||
               Util::EndsWith(lower, ".tar.bz2");
    }

    // Walk selected folders first so every installable file is discovered
    // before the first package is installed.
    static void CollectLocalInstallFiles(const DirEntry &entry, std::vector<DirEntry> *out, int depth = 0)
    {
        if (depth > 4 || Activities::Stopped())
            return;

        if (!entry.isDir)
        {
            if (IsInstallableLocalFile(entry.path))
                out->push_back(entry);
            return;
        }

        int err = 0;
        std::vector<DirEntry> entries = FS::ListDir(entry.path, &err);
        if (err)
            return;

        for (size_t i = 0; i < entries.size(); i++)
        {
            if (strcmp(entries[i].name, "..") == 0)
                continue;
            CollectLocalInstallFiles(entries[i], out, depth + 1);
        }
    }

    static void CollectRemoteInstallFiles(RemoteClient *client, const DirEntry &entry,
                                          std::vector<DirEntry> *out, int depth)
    {
        if (client == nullptr || depth > 64 || Activities::Stopped())
            return;

        if (!entry.isDir)
        {
            if (IsInstallableLocalFile(entry.path))
                out->push_back(entry);
            return;
        }

        std::vector<DirEntry> entries = client->ListDir(entry.path);
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (strcmp(entries[i].name, "..") == 0)
                continue;
            CollectRemoteInstallFiles(client, entries[i], out, depth + 1);
        }
    }

    void *InstallLocalPkgsThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        int failed = 0;
        int success = 0;
        int skipped = 0;
        int ret;

        std::vector<DirEntry> selected;
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(selected));
        else
            selected.push_back(selected_local_file);

        std::vector<DirEntry> files;
        for (size_t i = 0; i < selected.size(); i++)
            CollectLocalInstallFiles(selected[i], &files);

        for (size_t index = 0; index < files.size(); index++)
        {
            DirEntry &file = files[index];
            if (Activities::Stopped())
                break;
            Activities::CountCurrent((uint32_t)(index + 1), (uint32_t) files.size());
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], file.name);

            if (!file.isDir)
            {
                std::string path = std::string(file.path);
                path = Util::ToLower(path);
                if (Util::EndsWith(path,".pkg"))
                {
                    pkg_header header;
                    memset(&header, 0, sizeof(header));
                    if (FS::Head(file.path, (void *)&header, sizeof(header)) == 0)
                        failed++;
                    else
                    {
                        if (BE32(header.pkg_magic) == PKG_MAGIC)
                        {
                            Activities::ItemCurrent(file.path);
                            if ((ret = INSTALLER::InstallLocalPkg(file.path, &header)) <= 0)
                            {
                                if (ret == -1)
                                {
                                    sprintf(activity_message, "%s - %s", file.name, lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                                    sceKernelUsleep(3000000);
                                }
                                else if (ret == -2)
                                {
                                    sprintf(activity_message, "%s - %s", file.name, lang_strings[STR_ALREADY_INSTALLED_MSG]);
                                    sceKernelUsleep(3000000);
                                }
                                failed++;
                            }
                            else
                                success++;
                        }
                        else
                            skipped++;
                    }
                }
                else if (Util::EndsWith(path,".zip") || Util::EndsWith(path,".rar") || Util::EndsWith(path,".7z") ||
                         Util::EndsWith(path,".tar.xz") || Util::EndsWith(path,".tar.gz") || Util::EndsWith(path,".tar.bz2") )
                {
                    ArchiveEntry *entry = ZipUtil::GetPackageEntry(file.path);
                    if (entry != nullptr)
                    {
                        while (entry != nullptr)
                        {
                            Activities::ItemCurrent(entry->filename);
                            ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) malloc(sizeof(ArchivePkgInstallData));
                            memset(install_data, 0, sizeof(ArchivePkgInstallData));

                            std::string install_pkg_path = std::string(temp_folder) + "/" + entry->filename;
                            SplitFile *sp = new SplitFile(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE, INSTALL_ARCHIVE_PKG_WRITE_THROTTLE_DISTANCE);
                            
                            install_data->archive_entry = entry;
                            install_data->split_file = sp;
                            install_data->stop_write_thread = false;

                            int res = pthread_create(&install_data->thread, NULL, ExtractArchivePkg, install_data);

                            INSTALLER::InstallArchivePkg(entry->filename, install_data);

                            ArchiveEntry *previous = entry;
                            entry = ZipUtil::GetNextPackageEntry(entry);
                            free(previous);
                        }
                        success++;
                    }
                    else
                        skipped++;
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);
        }
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        return NULL;
    }

    void InstallLocalPkgs()
    {
        sprintf(status_message, "%s", "");
        int res = pthread_create(&bk_activity_thid, NULL, InstallLocalPkgsThread, NULL);
        if (res != 0)
        {
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        FS::MkDirs(target.c_str());
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            if (!it->isDir)
            {
                Activities::ItemCurrent("\"" + std::string(it->path) + "\" to \"" + target + "\"");
                int ret = ZipUtil::Extract(*it, target.c_str());
                if (ret == 0)
                {
                    sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name);
                    sceKernelUsleep(100000);
                }
            }
        }
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ExtractLocalZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = extract_zip_folder;

        int res = pthread_create(&bk_activity_thid, NULL, ExtractZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *ExtractRemoteZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        std::shared_ptr<RemoteClient> client = job->client;
        delete job;

        FS::MkDirs(target.c_str());
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            if (!it->isDir)
            {
                Activities::ItemCurrent("\"" + std::string(it->path) + "\" to \"" + target + "\"");
                int ret = ZipUtil::Extract(*it, target.c_str(), client.get());
                if (ret == 0)
                {
                    sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name);
                    sceKernelUsleep(100000);
                }
            }
        }
        multi_selected_remote_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ExtractRemoteZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_remote_files.size() > 0)
            std::copy(multi_selected_remote_files.begin(), multi_selected_remote_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_remote_file);
        job->target = extract_zip_folder;
        if (remote_settings != nullptr)
            job->client = RemotePool::AcquireShared(*remote_settings);
        if (job->client == nullptr)
        {
            sprintf(status_message, "%s", lang_strings[STR_FAILED_TO_EXTRACT]);
            delete job;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
            return;
        }

        int res = pthread_create(&bk_activity_thid, NULL, ExtractRemoteZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_remote_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *MakeZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_COMPRESS, STR_COMPRESSING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        zipFile zf = zipOpen64(target.c_str(), APPEND_STATUS_CREATE);
        if (zf != NULL)
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                if (Activities::Stopped())
                    break;

                Activities::ItemCurrent("\"" + std::string(it->path) + "\" to \"" + target + "\"");
                int res = ZipUtil::ZipAddPath(zf, it->path, strlen(it->directory) + 1, Z_DEFAULT_COMPRESSION);
                if (res <= 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
                    sceKernelUsleep(1000000);
                }
            }
            zipClose(zf, NULL);
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
        }
        multi_selected_local_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void MakeLocalZip()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        if (multi_selected_local_files.size() > 0)
            std::copy(multi_selected_local_files.begin(), multi_selected_local_files.end(), std::back_inserter(job->files));
        else
            job->files.push_back(selected_local_file);
        job->target = zip_file_path;

        int res = pthread_create(&bk_activity_thid, NULL, MakeZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *InstallLocalUrlPkgThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        sprintf(status_message, "%s", "");
        pkg_header header;
        char filename[2000];
        OrbisDateTime now;
        OrbisTick tick;
        sceRtcGetCurrentClockLocalTime(&now);
        sceRtcGetTick(&now, &tick);
        sprintf(filename, "%s/%lu.pkg", TMP_FOLDER_PATH, tick.mytick);

        std::string full_url = std::string(install_pkg_url.url);
        FileHost *filehost = FileHost::getFileHost(full_url, install_pkg_url.enable_alldebrid, install_pkg_url.enable_realdebrid);
        if (!filehost->IsValidUrl())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            Windows::SetModalMode(false);
            return NULL;
        }
        full_url = filehost->GetDownloadUrl();
        delete(filehost);

        if (full_url.empty())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            Windows::SetModalMode(false);
            return NULL;
        }
        size_t scheme_pos = full_url.find_first_of("://");
        size_t path_pos = full_url.find_first_of("/", scheme_pos + 3);
        std::string host = full_url.substr(0, path_pos);
        std::string path = full_url.substr(path_pos);

        BaseClient tmp_client;
        tmp_client.Connect(host.c_str(), install_pkg_url.username, install_pkg_url.password);

        sprintf(activity_message, "%s URL to %s", lang_strings[STR_DOWNLOADING], filename);
        int s = sizeof(pkg_header);
        memset(&header, 0, s);

        uint64_t total_size = 0;
        int ret = tmp_client.Size(path, &total_size);
        if (ret == 0)
        {
            sprintf(status_message, "%s", tmp_client.LastResponse());
            tmp_client.Quit();
            Windows::SetModalMode(false);
            return NULL;
        }
        tmp_client.SetTotalBytes(total_size);

        int is_performed = tmp_client.Get(filename, path);

        if (is_performed == 0)
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], tmp_client.LastResponse());
            tmp_client.Quit();
            Windows::SetModalMode(false);
            return NULL;
        }
        tmp_client.Quit();

        int in = FS::OpenRead(filename);
        if (in < 0)
        {
            sprintf(status_message, "%s - Error opening temp pkg file - %s", lang_strings[STR_FAILED], filename);
            Windows::SetModalMode(false);
            return NULL;
        }

        FS::Read(in, (void *)&header, s);
        FS::Close(in);
        if (BE32(header.pkg_magic) == PKG_MAGIC)
        {
            int ret;
            if ((ret = INSTALLER::InstallLocalPkg(filename, &header, true)) != 1)
            {
                if (ret == -1)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                    sceKernelUsleep(3000000);
                }
                else if (ret == -2)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_ALREADY_INSTALLED_MSG]);
                    sceKernelUsleep(3000000);
                }
                else if (ret == -3)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_FAIL_INSTALL_TMP_PKG_MSG]);
                    sceKernelUsleep(5000000);
                }
                if (ret != -3 && auto_delete_tmp_pkg)
                    FS::Rm(filename);
            }
        }

        Windows::SetModalMode(false);
        return NULL;
    }

    void *InstallRpiUrlPkgThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        json_object *params = json_object_new_object();
        JsonObjectRef params_ref(params);
        json_object_object_add(params, "url", json_object_new_string(install_pkg_url.url));
        json_object_object_add(params, "use_alldebrid", json_object_new_boolean(install_pkg_url.enable_alldebrid));
        json_object_object_add(params, "use_realdebrid", json_object_new_boolean(install_pkg_url.enable_realdebrid));
        json_object_object_add(params, "use_disk_cache", json_object_new_boolean(install_pkg_url.enable_disk_cache));

        const char *params_str = json_object_to_json_string(params);

        char host[128];
        sprintf(host, "http://127.0.0.1:%d", http_server_port);

        httplib::Client tmp_client(host);
        tmp_client.set_keep_alive(true);
        tmp_client.set_follow_location(true);
        tmp_client.set_connection_timeout(30);
        tmp_client.set_read_timeout(30);
        tmp_client.enable_server_certificate_verification(false);

        auto res = tmp_client.Post("/__local__/install_url", params_str, strlen(params_str), "application/json");
        if (res != nullptr && HTTP_SUCCESS(res->status))
        {
            json_object *jobj = json_tokener_parse(res->body.c_str());
            JsonObjectRef jobj_ref(jobj);
            if (jobj != nullptr)
            {
                json_object *result = json_object_object_get(jobj, "result");
                if (result != nullptr)
                {
                    bool success = json_object_get_boolean(json_object_object_get(result, "success"));
                    if (!success)
                    {
                        std::string error_message = JsonGetString(result, "error");
                        sprintf(status_message, "%s", error_message.c_str());
                        Windows::SetModalMode(false);
                    }
                }
            }
            else
            {
                Windows::SetModalMode(false);
            }
        }
        else
        {
            Windows::SetModalMode(false);
        }

        return NULL;
    }

    void InstallUrlPkg()
    {
        int res;
        sprintf(status_message, "%s", "");

        if (!install_pkg_url.enable_rpi)
            res = pthread_create(&bk_activity_thid, NULL, InstallLocalUrlPkgThread, NULL);
        else
            res = pthread_create(&bk_activity_thid, NULL, InstallRpiUrlPkgThread, NULL);

        if (res != 0)
        {
            Windows::SetModalMode(false);
        }
    }

    void Connect()
    {
        CONFIG::SaveConfig();

        if (strncmp(remote_settings->server, GOOGLE_DRIVE_BASE_URL, strlen(GOOGLE_DRIVE_BASE_URL)) == 0)
        {
            remoteclient = new GDriveClient();
            RemotePool::CurrentClient()->Connect("", "", "");
        }
        else if (strncmp(remote_settings->server, "https://", 8) == 0 || strncmp(remote_settings->server, "http://", 7) == 0)
        {
            if (strcmp(remote_settings->http_server_type, HTTP_SERVER_APACHE) == 0)
                remoteclient = new ApacheClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_MS_IIS) == 0)
                remoteclient = new IISClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_NGINX) == 0)
                remoteclient = new NginxClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_NPX_SERVE) == 0)
                remoteclient = new NpxServeClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_RCLONE) == 0)
                remoteclient = new RCloneClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_ARCHIVEORG) == 0)
                remoteclient = new ArchiveOrgClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_MYRIENT) == 0)
                remoteclient = new MyrientClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
                remoteclient = new GithubClient();
        }
        else if (strncmp(remote_settings->server, "webdavs://", 10) == 0 || strncmp(remote_settings->server, "webdav://", 9) == 0)
        {
            remoteclient = new WebDAVClient();
        }
        else if (strncmp(remote_settings->server, "smb://", 6) == 0)
        {
            remoteclient = new SmbClient();
        }
        else if (strncmp(remote_settings->server, "ftp://", 6) == 0)
        {
            FtpClient *client = new FtpClient();
            client->SetConnmode(FtpClient::pasv);
            client->SetCallbackBytes(1);
            client->SetCallbackXferFunction(FtpCallback);
            remoteclient = client;
        }
        else if (strncmp(remote_settings->server, "sftp://", 7) == 0)
        {
            remoteclient = new SFTPClient();
        }
        else if (strncmp(remote_settings->server, "nfs://", 6) == 0)
        {
            remoteclient = new NfsClient();
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_PROTOCOL_NOT_SUPPORTED]);
            selected_action = ACTION_NONE;
            return;
        }

        if (RemotePool::CurrentClient()->Connect(remote_settings->server, remote_settings->username, remote_settings->password))
        {
            RefreshRemoteFiles(false);

            if (RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_FTP)
            {
                int res = pthread_create(&ftp_keep_alive_thid, NULL, KeepAliveThread, NULL);
            }
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAIL_TIMEOUT_MSG], RemotePool::CurrentClient()->LastResponse());
            if (RemotePool::CurrentClient() != nullptr)
            {
                RemotePool::CurrentClient()->Quit();
                delete RemotePool::CurrentClient();
                remoteclient = nullptr;
            }
        }
        selected_action = ACTION_NONE;
    }

    void Disconnect()
    {
        if (RemotePool::CurrentClient() != nullptr)
        {
            if (RemotePool::CurrentClient()->IsConnected())
                RemotePool::CurrentClient()->Quit();
            multi_selected_remote_files.clear();
            remote_files.clear();
            sprintf(status_message, "%s", "");
            delete RemotePool::CurrentClient();
            remoteclient = nullptr;
        }
    }

    void SelectAllLocalFiles()
    {
        for (int i = 0; i < local_files.size(); i++)
        {
            if (strcmp(local_files[i].name, "..") != 0)
                multi_selected_local_files.insert(local_files[i]);
        }
    }

    void SelectAllRemoteFiles()
    {
        for (int i = 0; i < remote_files.size(); i++)
        {
            if (strcmp(remote_files[i].name, "..") != 0)
                multi_selected_remote_files.insert(remote_files[i]);
        }
    }

    void *KeepAliveThread(void *argp)
    {
        long idle;
        while (RemotePool::CurrentClient() != nullptr && RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_FTP && RemotePool::CurrentClient()->IsConnected())
        {
            FtpClient *client = (FtpClient *)RemotePool::CurrentClient();
            idle = client->GetIdleTime();
            if (idle > 60000000)
            {
                if (!client->Ping())
                {
                    client->Quit();
                    sprintf(status_message, "%s", lang_strings[STR_REMOTE_TERM_CONN_MSG]);
                    return NULL;
                }
            }
            sceKernelUsleep(500000);
        }
        return NULL;
    }

    int CopyOrMoveLocalFile(const char *src, const char *dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 0;
        Activities::ItemCurrent(src);
        int ret;
        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            if (isCopy)
                return FS::Copy(src, dest, []() { return Activities::Stopped(); });
            else
                return FS::Move(src, dest, []() { return Activities::Stopped(); });
        }

        return 1;
    }

    int CopyOrMove(const DirEntry &src, const char *dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 1;
        Activities::ItemCurrent(src.path);

        int ret;
        if (src.isDir)
        {
            int err;
            if (!isCopy && !FS::FolderExists(dest))
            {
                errno = 0;
                int ret = rename(src.path, dest);
                if (ret != 0 && errno != EXDEV && errno != EEXIST)
                {
                    return 0;
                }
            }

            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                    {
                        free(new_path);
                        continue;
                    }

                    ret = CopyOrMove(entries[i], new_path, isCopy);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], entries[i].path);
                    ret = CopyOrMoveLocalFile(entries[i].path, new_path, isCopy);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }

            if (!isCopy && FS::FolderExists(src.path))
            {
                FS::RmDir(src.path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], src.name);
            ret = CopyOrMoveLocalFile(src.path, new_path, isCopy);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *MoveLocalFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);

            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
                CopyOrMove(*it, new_path, false);
            }
            else
            {
                CopyOrMove(*it, target.c_str(), false);
            }
        }
        local_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void MoveLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;
        int res = pthread_create(&bk_activity_thid, NULL, MoveLocalFilesThread, job);
        if (res != 0)
        {
            delete job;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    void *CopyLocalFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_NATIVE, ACTIVITY_LOCAL);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            bool same_folder = strcmp(it->directory, target.c_str()) == 0;
            std::string dest_name = it->name;
            if (same_folder)
                dest_name = UniqueLocalName(target, it->name);

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", dest_name.c_str());

            if (it->isDir)
            {
                if (!same_folder && strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                CopyOrMove(*it, new_path, true);
            }
            else if (same_folder)
            {
                CopyOrMoveLocalFile(it->path, new_path, true);
            }
            else
            {
                CopyOrMove(*it, target.c_str(), true);
            }
        }
        local_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void CopyLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;
        int res = pthread_create(&bk_activity_thid, NULL, CopyLocalFilesThread, job);
        if (res != 0)
        {
            delete job;
            local_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyOrMoveRemoteFile(const std::string &src, const std::string &dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 0;
        Activities::ItemCurrent(src);
        int ret;
        if (Activities::OverwriteType() == OVERWRITE_PROMPT && RemotePool::CurrentClient()->FileExists(dest))
        {
            PromptOverwrite(dest.c_str());
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && RemotePool::CurrentClient()->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (confirm_state == CONFIRM_YES)
        {
            if (isCopy)
                return RemotePool::CurrentClient()->Copy(src, dest);
            else
                return RemotePool::CurrentClient()->Move(src, dest);
        }

        return 1;
    }

    void *MoveRemoteFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
                int res = CopyOrMoveRemoteFile(it->path, new_path, false);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
            else
            {
                int res = CopyOrMoveRemoteFile(it->path, new_path, false);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
        }
        remote_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void MoveRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;
        int res = pthread_create(&bk_activity_thid, NULL, MoveRemoteFilesThread, job);
        if (res != 0)
        {
            delete job;
            remote_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int CopyRemotePath(const DirEntry &src, const char *dest)
    {
        if (Activities::Stopped())
            return 1;
        Activities::ItemCurrent(src.path);

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = RemotePool::CurrentClient()->ListDir(src.path);
            RemotePool::CurrentClient()->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                        continue;

                    RemotePool::CurrentClient()->Mkdir(new_path);
                    ret = CopyRemotePath(entries[i], new_path);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], entries[i].path);
                    RemotePool::CurrentClient()->SetTotalBytes(entries[i].file_size);
                    RemotePool::CurrentClient()->ResetTransferredBytes();
                    ret = CopyOrMoveRemoteFile(entries[i].path, new_path, true);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], src.name);
            ret = CopyOrMoveRemoteFile(src.path, new_path, true);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *CopyRemoteFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        ThreadClient thread_client;
        if (thread_client.held == nullptr)
        {
            Windows::SetModalMode(false);
            return NULL;
        }

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                int res = CopyRemotePath(*it, new_path);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
            else
            {
                int res = CopyRemotePath(*it, new_path);
                if (res == 0)
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
        }
        remote_paste_files.clear();
        Windows::SetModalMode(false);
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void CopyRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;
        int res = pthread_create(&bk_activity_thid, NULL, CopyRemoteFilesThread, job);
        if (res != 0)
        {
            delete job;
            remote_paste_files.clear();
            Windows::SetModalMode(false);
        }
    }

    int DownloadAndInstallPkg(const std::string &filename, pkg_header *header)
    {
        char local_file[2000];
        OrbisDateTime now;
        OrbisTick tick;
        sceRtcGetCurrentClockLocalTime(&now);
        sceRtcGetTick(&now, &tick);
        sprintf(local_file, "%s/%lu.pkg", temp_folder, tick.mytick);

        sprintf(activity_message, "%s %s to %s", lang_strings[STR_DOWNLOADING], filename.c_str(), local_file);
        uint64_t total_size = 0;
        RemotePool::CurrentClient()->Size(filename, &total_size);
        RemotePool::CurrentClient()->SetTotalBytes(total_size);
        RemotePool::CurrentClient()->ResetTransferredBytes();
        int ret = RemotePool::CurrentClient()->Get(local_file, filename);
        if (ret == 0)
            return 0;

        return INSTALLER::InstallLocalPkg(local_file, header, true);
    }

    void *DownloadAndInstallPkgThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        DownloadPkgData* pkg_data = (DownloadPkgData*) argp;

        int ret;
        char local_file[2000];
        OrbisDateTime now;
        OrbisTick tick;
        sceRtcGetCurrentClockLocalTime(&now);
        sceRtcGetTick(&now, &tick);
        sprintf(local_file, "%s/%lu.pkg", temp_folder, tick.mytick);

        sprintf(activity_message, "%s %s to %s", lang_strings[STR_DOWNLOADING], pkg_data->path, local_file);
        uint64_t total_size = 0;
        pkg_data->client->Size(pkg_data->path, &total_size);
        pkg_data->client->SetTotalBytes(total_size);
        pkg_data->client->ResetTransferredBytes();

        ret = pkg_data->client->Get(local_file, pkg_data->path);
        if (ret == 0 || Activities::Stopped())
        {
            FS::Rm(local_file);
            delete pkg_data->client;
            free(pkg_data->header);
            free(pkg_data->path);
            free(pkg_data);

            Windows::SetModalMode(false);
            return NULL;
        }

        ret = INSTALLER::InstallLocalPkg(local_file, pkg_data->header, true);
        if (ret == 0)
            FS::Rm(local_file);

        delete pkg_data->client;
        free(pkg_data->header);
        free(pkg_data->path);
        free(pkg_data);
        Windows::SetModalMode(false);

        return NULL;
    }

    int DownloadAndInstallPkg(RemoteClient *client, const std::string &path, pkg_header *header)
    {
        sprintf(status_message, "%s", "");
        DownloadPkgData *pkg_data = (DownloadPkgData*) malloc(sizeof(DownloadPkgData));
        pkg_data->header = (pkg_header*) malloc(sizeof(pkg_header));
        pkg_data->path = (char*) malloc(2048);
        pkg_data->client = client;
        memcpy(pkg_data->header, header, sizeof(pkg_header));
        snprintf(pkg_data->path, 2047, "%s", path.c_str());

        int res = pthread_create(&bk_activity_thid, NULL, DownloadAndInstallPkgThread, pkg_data);
        if (res != 0)
        {
            remote_paste_files.clear();
            Windows::SetModalMode(false);
            return 0;
        }
        return 1;
    }

    void CreateLocalFile(char *filename)
    {
        std::string new_file = FS::GetPath(local_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!FS::FileExists(temp_file))
                break;
            temp_file = new_file + "." + std::to_string(i);
            i++;
        }
        int f = FS::Create(temp_file);
        FS::Close(f);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", temp_file.c_str());
    }

    void CreateRemoteFile(char *filename)
    {
        std::string new_file = FS::GetPath(remote_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!RemotePool::CurrentClient()->FileExists(temp_file))
                break;
            temp_file = new_file + "." + std::to_string(i);
            i++;
        }

        OrbisTick tick;
        sceRtcGetCurrentTick(&tick);
        std::string local_tmp = std::string(DATA_PATH) + "/" + std::to_string(tick.mytick);
        int f = FS::Create(local_tmp);
        FS::Close(f);
        RemotePool::CurrentClient()->Put(local_tmp, temp_file);
        FS::Rm(local_tmp);
        RefreshRemoteFiles(false);
        sprintf(remote_file_to_select, "%s", temp_file.c_str());
    }

    void RestartServer()
    {
        PAYLOAD::StopEzRemoteServer();
        sleep(2);
        PAYLOAD::StartEzRemoteServer();
        sleep(2);
    }

    void GetBackgroundDownloadProgress()
    {
        httplib::Client client = httplib::Client("http://127.0.0.1:" + std::to_string(http_int_server_port));

        if (auto res = client.Get("/get_download_state"))
        {
            if (HTTP_SUCCESS(res->status))
            {
                bg_download_progress.clear();

                json_object *jobj = json_tokener_parse(res->body.c_str());
                JsonObjectRef jobj_ref(jobj);
                if (jobj != nullptr && json_object_get_type(jobj) == json_type_array)
                {
                    struct array_list *progress_list = json_object_get_array(jobj);

                    for (size_t idx = 0; idx < progress_list->length; ++idx)
                    {
                        DownloadProgress progress;

                        json_object *progress_obj = (json_object *)array_list_get_idx(progress_list, idx);
                        progress.path = JsonGetString(progress_obj, "path");
                        progress.bytes_transfered = json_object_get_uint64(json_object_object_get(progress_obj, "bytes_transfered"));
                        progress.file_size = json_object_get_uint64(json_object_object_get(progress_obj, "file_size"));
                        progress.state = state_strings[json_object_get_int(json_object_object_get(progress_obj, "state"))];
                        progress.timestamp = json_object_get_uint64(json_object_object_get(progress_obj, "timestamp"));

                        bg_download_progress.push_back(progress);
                    }
                }
            }
            else
            {
                snprintf(status_message, 1024, "Failed to get the download progress from ezRemote Server");
            }
        }
    }

    RemoteClient *CreateRemoteClient(RemoteSettings *settings)
    {
        if (strncmp(settings->server, GOOGLE_DRIVE_BASE_URL, strlen(GOOGLE_DRIVE_BASE_URL)) == 0)
            return new GDriveClient();

        if (strncmp(settings->server, "https://", 8) == 0 || strncmp(settings->server, "http://", 7) == 0)
        {
            if (strcmp(settings->http_server_type, HTTP_SERVER_APACHE) == 0)
                return new ApacheClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MS_IIS) == 0)
                return new IISClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NGINX) == 0)
                return new NginxClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NPX_SERVE) == 0)
                return new NpxServeClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_RCLONE) == 0)
                return new RCloneClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_ARCHIVEORG) == 0)
                return new ArchiveOrgClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MYRIENT) == 0)
                return new MyrientClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
                return new GithubClient();
            return nullptr;
        }

        if (strncmp(settings->server, "webdavs://", 10) == 0 || strncmp(settings->server, "webdav://", 9) == 0)
            return new WebDAVClient();

        if (strncmp(settings->server, "smb://", 6) == 0)
            return new SmbClient();

        if (strncmp(settings->server, "ftp://", 6) == 0)
        {
            FtpClient *client = new FtpClient();
            client->SetConnmode(FtpClient::pasv);
            client->SetCallbackBytes(1);
            client->SetCallbackXferFunction(FtpCallback);
            return client;
        }

        if (strncmp(settings->server, "sftp://", 7) == 0)
            return new SFTPClient();

        if (strncmp(settings->server, "nfs://", 6) == 0)
            return new NfsClient();

        return nullptr;
    }

    static bool LocalPathExists(const std::string &path)
    {
        return FS::FileExists(path.c_str()) || FS::IsFolder(path.c_str()) == 1;
    }

    std::string UniqueLocalName(const std::string &dir, const std::string &name)
    {
        std::string sep = FS::hasEndSlash(dir.c_str()) ? "" : "/";
        if (!LocalPathExists(dir + sep + name))
            return name;

        size_t dot = name.find_last_of('.');
        std::string base = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
        std::string ext = (dot == std::string::npos || dot == 0) ? "" : name.substr(dot);

        for (int index = 2; index < 10000; index++)
        {
            char candidate[512];
            snprintf(candidate, sizeof(candidate), "%s (%d)%s", base.c_str(), index, ext.c_str());
            if (!LocalPathExists(dir + sep + candidate))
                return std::string(candidate);
        }

        return name;
    }

    bool DeleteRemoteTree(RemoteClient *client, const std::string &path, int depth)
    {
        if (Activities::Stopped())
            return false;

        if (depth > 64)
            return false;

        if (client->RecursiveDeleteIsAtomic())
            return client->Rmdir(path, true);

        std::vector<DirEntry> entries = client->ListDir(path);
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;

            if (strcmp(entries[i].name, ".") == 0 || strcmp(entries[i].name, "..") == 0)
                continue;

            if (Activities::Stopped())
                return false;

            if (entries[i].isDir)
            {
                if (!DeleteRemoteTree(client, entries[i].path, depth + 1))
                    return false;
            }
            else
            {
                snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETING], entries[i].path);
                Activities::ItemCurrent(entries[i].path);
                if (!client->Delete(entries[i].path))
                    return false;
            }
        }

        return client->Rmdir(path, false);
    }

    int DownloadAndInstallPkg(const std::string &filename, pkg_header *header, RemoteClient *client)
    {
        return DownloadAndInstallPkg(client, filename, header);
    }

    int InstallPkgByDownload(RemoteClient *client, const std::string &path, pkg_header *header)
    {
        // Synchronous on purpose: the caller owns the client and would delete
        // it as soon as this returns. The async variant transfers ownership to
        // its worker thread, which is not the contract here.
        char local_file[2000];
        snprintf(local_file, sizeof(local_file), "%s/%llu.pkg", temp_folder,
                 (unsigned long long) Util::GetTick());

        snprintf(activity_message, 1024, "%s %s to %s", lang_strings[STR_DOWNLOADING],
                 path.c_str(), local_file);
        uint64_t size = 0;
        client->Size(path, &size);
        client->SetTotalBytes(size);
        client->ResetTransferredBytes();

        if (Activities::Stopped())
        {
            return 0;
        }

        int ret = client->Get(local_file, path);
        if (ret == 0 || Activities::Stopped())
        {
            FS::Rm(local_file);
            return 0;
        }

        // Downloading is cancellable. Once the package is handed to the
        // installer, interrupting it would leave an inconsistent install.
        Activities::SetCancellable(false);
        ret = INSTALLER::InstallLocalPkg(local_file, header, true);
        Activities::SetCancellable(true);
        if (ret == 0)
            FS::Rm(local_file);
        return ret;
    }

    int InstallPkgByStreaming(RemoteClient *stream_client, const std::string &stream_path,
                              const std::string &cache_key)
    {
        SplitPkgInstallData *install_data = (SplitPkgInstallData*) malloc(sizeof(SplitPkgInstallData));
        memset(install_data, 0, sizeof(SplitPkgInstallData));

        std::string install_pkg_path = std::string(temp_folder) + "/" + std::to_string(Util::GetTick()) + ".pkg";
        SplitFile *sp = CreateFileStream(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE/2);

        install_data->split_file = sp;
        install_data->remote_client = stream_client;
        install_data->path = stream_path;
        stream_client->Size(stream_path, (uint64_t*)&install_data->size);
        install_data->stop_write_thread = false;
        install_data->delete_client = true;

        pthread_create(&install_data->thread, NULL, DownloadSplitPkg, install_data);

        Activities::SetCancellable(false);
        int ret = INSTALLER::InstallSplitPkg(cache_key, install_data, false);
        Activities::SetCancellable(true);

        if (Activities::Stopped())
            FS::Rm(install_pkg_path.c_str());

        return ret;
    }

    int InstallPkgByProxy(const std::string &url, pkg_header *header, const std::string &title)
    {
        Activities::SetCancellable(false);
        int ret = INSTALLER::InstallRemotePkg(url, header, title);
        Activities::SetCancellable(true);
        return ret;
    }

    int InstallRemotePkgFile(RemoteSettings *settings, RemoteClient *client, const std::string &path,
                             pkg_header *header, uint64_t file_size)
    {
        if (!settings->enable_rpi)
            return InstallPkgByDownload(client, path, header);

        if (settings->enable_disk_cache)
            return InstallPkgByStreaming(INSTALLER::GetRemoteClient(settings), path, path);

        std::string url = INSTALLER::getRemoteUrl(settings, client, path, file_size, true);
        std::string title = INSTALLER::GetRemotePkgTitle(client, path, header);
        return InstallPkgByProxy(url, header, title);
    }

    void StopServer()
    {
        httplib::Client tmp_client(std::string("http://127.0.0.1:") + std::to_string(http_int_server_port));
        tmp_client.set_connection_timeout(1);
        tmp_client.Get("/stop");
    }

    int ClearDownloadHistory()
    {
        httplib::Client tmp_client(std::string("http://127.0.0.1:") + std::to_string(http_int_server_port));
        tmp_client.set_connection_timeout(2);
        if (auto res = tmp_client.Post("/clear_download_history", "{}", "application/json"))
        {
            if (HTTP_SUCCESS(res->status))
            {
                bg_download_progress.clear();
                return 1;
            }
        }

        return 0;
    }
}
