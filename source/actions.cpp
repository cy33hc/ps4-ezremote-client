#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <mutex>
#include <errno.h>
#include <stdarg.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

namespace Actions
{
    #define PARALLEL_DOWNLOAD_CHUNK_SIZE (1024 * 1024)
    // Pieces in flight (queued, waiting to be written to disk) are capped at this
    // many times the number of worker threads. Each worker additionally holds one
    // staging buffer, so download memory stays bounded at roughly three chunk
    // sizes per thread no matter how large the file is.
    #define PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD 2

    // Resume sidecar format. The version, partition count and file size must all
    // match the current configuration, otherwise the sidecar - and the part file -
    // is discarded and the download starts over.
    #define PARALLEL_STATE_MAGIC 0x455A5044u // "EZPD"
    #define PARALLEL_STATE_VERSION 1u

    // -----------------------------------------------------------------------
    // Parallel partitioned downloads.
    //
    // The file is split into N = parallel_download_threads static partitions
    // of ceil(total/N) bytes. One worker thread per partition streams its
    // range through a single long-lived request; a staging buffer publishes
    // each finished 1 MB piece to a capped FIFO queue; one writer thread
    // lands the pieces at their absolute offsets and keeps the resume
    // sidecar up to date.
    //
    // A monotonic coordinator owns the part file's allocated size: worker i
    // grows the file up to its start offset (zero-filled) before opening its
    // request, the writer bumps the same counter under the same lock after
    // each piece, and the file is never shrunk - so no connection can idle
    // during zero-fill and no extension can cut off bytes another thread
    // already landed.
    // -----------------------------------------------------------------------

    struct ParallelJob
    {
        const char *src;
        std::string part_path; // target of the staggered pre-allocation
        uint64_t total_size;
        uint64_t num_parts;
        uint64_t part_size;    // partition width; the last one may be smaller
        uint64_t total_landed; // bytes written to the part file so far
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS]; // bytes landed per partition
        char error[256];  // first failure reason, for the status message
        uint64_t activity_id; // the job's activity: progress and cancel checks
        int part_fd;       // shared part-file descriptor
        int state_fd;      // shared progress sidecar descriptor, -1 when absent
        int retries;       // extra attempts after the first, from the site settings
        RemoteSettings *settings; // site settings: worker connections and retries
        ParallelProgressFn progress_fn; // optional caller-side progress hook
        void *progress_arg;
    };

    // One worker per partition. resume_at is the first byte still missing in
    // the partition (start + the landed prefix from the state sidecar).
    struct ParallelPartArg
    {
        ParallelJob *job;
        int index;
        uint64_t start;
        uint64_t end;
        uint64_t resume_at;
    };

    struct ParallelPendingChunk
    {
        uint64_t part;   // partition the piece belongs to
        uint64_t offset; // absolute file offset of the piece
        uint64_t size;
        char *data; // malloc'd piece buffer owned by the queue
        ParallelPendingChunk *next;
    };

    // Resume sidecar: the landed prefix of every partition.
    struct ParallelState
    {
        uint32_t magic;
        uint32_t version;
        uint32_t num_parts;
        uint32_t reserved;
        uint64_t total_size; // the file this sidecar describes
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS];
    };

    // Per-worker streaming context handed to the range callback.
    struct ParallelStreamCtx
    {
        ParallelJob *job;
        int part;
        uint64_t start;        // file offset the current attempt streams from
        uint64_t published;    // bytes of this attempt already queued for writing
        char *staging;         // worker-owned staging buffer; handed to the
                               // queue piece by piece (nullptr once consumed)
        uint64_t staging_fill;
        bool aborted;          // the consumer asked to stop (cancel or abort)
    };

    static std::mutex parallel_mutex;
    static char parallel_error[256];
    static std::mutex parallel_queue_mutex;
    static std::condition_variable parallel_queue_cv;
    static ParallelPendingChunk *parallel_queue_head;
    static ParallelPendingChunk *parallel_queue_tail;
    static uint64_t parallel_queue_count;
    static uint64_t parallel_queue_cap;
    static std::atomic<bool> parallel_abort{false};

    // Staggered pre-allocation coordinator. The part file is only ever grown
    // (zero-filled up to a partition's start offset), never shrunk, and the
    // writer keeps allocated in step with its writes under the same lock, so
    // a late extension can never cut off bytes another thread already wrote.
    static std::mutex parallel_alloc_mutex;
    static uint64_t parallel_allocated;

    // Workers that have not finished yet. The writer exits when the queue is
    // empty and no worker is left to feed it, even if the file is incomplete.
    static std::atomic<int> parallel_workers_remaining{0};

    // The partitioned pipeline (queue, abort flag, allocator) is one global
    // instance, so this lock is held for the whole run of a parallel
    // download. A second concurrent job waits for the lock - its activity
    // reports "Pending" - instead of racing on the shared state.
    static std::mutex parallel_job_mutex;

    // Only one overwrite question is shown at a time; the answer belongs to the
    // operation that asked it.
    static std::mutex confirm_mutex;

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
    // client while a background operation is running.
    struct ThreadClient
    {
        std::shared_ptr<RemoteClient> held;

        // Defaults to the site the native UI is browsing; web copy jobs pass
        // their own site settings so a worker never uses the wrong connection.
        explicit ThreadClient(RemoteSettings *settings = remote_settings)
        {
            if (settings != nullptr)
                held = RemotePool::AcquireShared(*settings);
            RemotePool::SetThreadClient(held.get());
        }

        ~ThreadClient()
        {
            RemotePool::SetThreadClient(nullptr);
        }
    };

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

    // Retry backoff in 100 ms slices, so a cancel request ends the wait
    // immediately instead of after the full sleep. Returns false when the
    // activity should stop, true when the whole interval elapsed.
    static bool SleepUnlessStopped(uint64_t microseconds)
    {
        while (microseconds > 0)
        {
            if (Activities::Stopped())
                return false;
            uint64_t slice = MIN((uint64_t)100000, microseconds);
            sceKernelUsleep((uint32_t)slice);
            microseconds -= slice;
        }
        return true;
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

    // True when the job should stop: process shutdown or the user cancelled
    // the job's activity. Worker threads do not own the activity, so the id
    // is captured by the job instead of using the thread-local Stopped().
    static bool ParallelStopped(const ParallelJob *job)
    {
        return Activities::ShutdownRequested() || Activities::IsCancelled(job->activity_id);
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

    // Feeds the job's activity with the aggregate landed count, so the UI
    // shows one progress bar for the whole file instead of per-worker counts.
    // When the caller supplied a progress hook (web copy jobs) it replaces
    // the activity update, so the two cannot fight over the same counters.
    static void ParallelReportProgress(const ParallelJob *job)
    {
        if (job->progress_fn != nullptr)
        {
            job->progress_fn(job->progress_arg, job->total_landed);
            return;
        }

        if (job->activity_id != 0)
            Activities::Progress(job->activity_id, job->total_landed, job->total_size);
        else
            Activities::ProgressCurrent(job->total_landed, job->total_size);
    }

    static void ParallelSetRetryMessage(const ParallelJob *job, int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        if (job->activity_id != 0)
            Activities::Message(job->activity_id, message);
        else
            Activities::MessageCurrent(message);
    }

    // Coordinator: extends the part file so that target is inside it. It only
    // ever grows the file (never shrinks it) and is serialized with the
    // writer's piece writes under the same lock, so parallel_allocated always
    // equals the true file size. truncate() zero-fills the new tail, which is
    // what keeps the not-yet-landed regions free of garbage on any filesystem.
    static bool ParallelEnsureAllocated(ParallelJob *job, uint64_t target)
    {
        std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
        if (target <= parallel_allocated)
            return true;

        if (FS::SetSize(job->part_path, target) != 0)
            return false;

        parallel_allocated = target;
        return true;
    }

    // Publishes one piece to the FIFO write queue, blocking while the queue
    // is at capacity so download memory stays bounded. Pieces do not have to
    // be published in order: the writer lands each piece at its absolute
    // offset. Takes ownership of data on every path - it is queued on
    // success, or freed here when the job is stopping or memory ran out -
    // so the caller must not free or reuse it afterwards. Returns false when
    // the piece was not queued (the job is stopping, or memory ran out); the
    // caller then stops the transfer.
    static bool ParallelPublish(ParallelJob *job, uint64_t part, uint64_t offset,
                                char *data, uint64_t size)
    {
        // Allocate outside the queue lock so an out-of-memory stop does not
        // re-enter the queue mutex through ParallelStop().
        ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
        if (node == nullptr)
        {
            free(data);
            free(node);
            ParallelJobError(job, "worker out of memory (queue piece)");
            ParallelStop();
            return false;
        }

        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            while (parallel_queue_count >= parallel_queue_cap && !parallel_abort && !ParallelStopped(job))
                parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

            if (parallel_abort || ParallelStopped(job))
            {
                // Job stopping: the piece was never queued, so drop it here.
                free(node);
                free(data);
                return false;
            }

            node->part = part;
            node->offset = offset;
            node->size = size;
            node->data = data;
            node->next = nullptr;
            if (parallel_queue_tail != nullptr)
                parallel_queue_tail->next = node;
            else
                parallel_queue_head = node;
            parallel_queue_tail = node;
            parallel_queue_count++;
            parallel_queue_cv.notify_all();
        }
        return true;
    }

    // Range callback: stages received bytes and publishes each finished
    // PARALLEL_DOWNLOAD_CHUNK_SIZE piece. Blocking here while the queue is
    // full is the backpressure - the transfer stalls reading the socket,
    // which throttles the connection instead of buffering in memory. Each
    // full piece is handed to the queue as-is (no copy) and a fresh staging
    // buffer is malloc'd for the next piece, so the buffer the writer lands
    // is owned by the queue from the moment it is published.
    static int ParallelStreamData(void *ctxp, const void *data, uint64_t len)
    {
        ParallelStreamCtx *ctx = (ParallelStreamCtx *)ctxp;
        const char *src = (const char *)data;
        uint64_t remaining = len;

        if (parallel_abort || ParallelStopped(ctx->job))
        {
            ctx->aborted = true;
            return 0;
        }

        while (remaining > 0)
        {
            uint64_t take = MIN(PARALLEL_DOWNLOAD_CHUNK_SIZE - ctx->staging_fill, remaining);
            memcpy(ctx->staging + ctx->staging_fill, src, (size_t)take);
            ctx->staging_fill += take;
            src += take;
            remaining -= take;

            if (ctx->staging_fill == PARALLEL_DOWNLOAD_CHUNK_SIZE)
            {
                if (!ParallelPublish(ctx->job, (uint64_t)ctx->part, ctx->start + ctx->published,
                                     ctx->staging, PARALLEL_DOWNLOAD_CHUNK_SIZE))
                {
                    // Publish took ownership of the buffer (and freed it).
                    ctx->staging = nullptr;
                    ctx->aborted = true;
                    return 0;
                }
                ctx->published += PARALLEL_DOWNLOAD_CHUNK_SIZE;
                ctx->staging_fill = 0;

                // The staging buffer is now owned by the queue: take a fresh
                // one for the next piece.
                ctx->staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (ctx->staging == nullptr)
                {
                    ParallelJobError(ctx->job, "worker out of memory (staging)");
                    ParallelStop();
                    ctx->aborted = true;
                    return 0;
                }
            }
        }

        return (int)len;
    }

    // Worker body: streams one partition through its range request and
    // publishes the pieces. Runs under ParallelPartThread, which accounts for
    // the worker slot on the way out.
    static void ParallelPartRun(ParallelPartArg *arg)
    {
        ParallelJob *job = arg->job;

        // Nothing to do for a partition beyond the file size, or one the
        // state sidecar already fully landed.
        if (arg->resume_at >= arg->end)
            return;

        // Staggered pre-allocation: extend the part file up to this
        // partition's start offset before any connection is opened, so the
        // range request never idles while the disk zero-fills. The
        // coordinator only grows the file, so extensions running out of
        // order are harmless.
        if (!ParallelEnsureAllocated(job, arg->start))
        {
            ParallelJobError(job, "part %d: cannot pre-allocate to %llu: %s",
                             arg->index, (unsigned long long)arg->start, strerror(errno));
            ParallelStop();
            return;
        }

        ThreadClient thread_client(job->settings);
        if (thread_client.held == nullptr)
        {
            // This partition cannot be downloaded; the job ends incomplete
            // and the part file stays behind for the next resume.
            ParallelJobError(job, "no connection available for worker %d", arg->index);
            return;
        }

        RemoteClient *client = RemotePool::CurrentClient();

        char *staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
        if (staging == nullptr)
        {
            ParallelJobError(job, "worker %d out of memory (staging)", arg->index);
            return;
        }

        const int attempts = job->retries + 1;
        uint64_t next_offset = arg->resume_at;
        bool streamed = false;

        for (int attempt = 0; attempt < attempts && !streamed; attempt++)
        {
            if (ParallelStopped(job) || parallel_abort)
                break;

            // A previous attempt may have handed staging to the queue; take
            // a fresh buffer in that case.
            if (staging == nullptr)
            {
                staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (staging == nullptr)
                {
                    ParallelJobError(job, "worker %d out of memory (staging)", arg->index);
                    break;
                }
            }

            ParallelStreamCtx ctx;
            ctx.job = job;
            ctx.part = arg->index;
            ctx.start = next_offset;
            ctx.published = 0;
            ctx.staging = staging;
            ctx.staging_fill = 0;
            ctx.aborted = false;

            int rc = client->GetRangeStream(job->src, &ctx, next_offset, arg->end - next_offset,
                                            ParallelStreamData);
            // The callback hands full pieces to the queue as-is and keeps a
            // fresh buffer in ctx.staging; adopt whichever buffer the worker
            // still owns (nullptr once it has been consumed) so the local
            // pointer never goes stale.
            staging = ctx.staging;

            if (rc == 1)
            {
                // Publish the tail piece; it is partial only at the file end.
                bool tail_ok = true;
                if (ctx.staging_fill != 0)
                {
                    tail_ok = (ctx.staging != nullptr) &&
                              ParallelPublish(job, (uint64_t)arg->index, ctx.start + ctx.published,
                                              ctx.staging, ctx.staging_fill);
                    staging = nullptr; // handed off: queued, or freed inside Publish
                }
                if (tail_ok)
                    streamed = true;
                break;
            }

            if (ctx.aborted || ParallelStopped(job) || parallel_abort)
                break; // cancelled or aborted, not a transfer failure

            ParallelJobError(job, "part %d at %llu: %s",
                             arg->index, (unsigned long long)next_offset, client->LastResponse());
            if (attempt + 1 < attempts)
            {
                ParallelSetRetryMessage(job, attempt + 1, job->retries);
                // Cancel-aware backoff: the job's stop flag ends the wait
                // early instead of sleeping the full second.
                for (int slice = 0; slice < 10; slice++)
                {
                    if (ParallelStopped(job) || parallel_abort)
                        break;
                    sceKernelUsleep(100000);
                }
            }

            // Resume after the last piece that reached the queue; the writer
            // still lands those pieces, so the retry only covers the gap.
            next_offset = ctx.start + ctx.published;
        }

        free(staging);
    }

    static void *ParallelPartThread(void *argp)
    {
        ParallelPartRun((ParallelPartArg *)argp);

        // Account for this worker before waking the writer: once the queue is
        // empty and no worker is left, the job cannot finish any further.
        parallel_workers_remaining.fetch_sub(1);
        std::lock_guard<std::mutex> lk(parallel_queue_mutex);
        parallel_queue_cv.notify_all();
        return nullptr;
    }

    // Consumer: lands pieces as they arrive, in any order. Each piece is
    // written at its absolute offset under the allocation coordinator lock,
    // which keeps the allocated size in step with the writes so a staggered
    // pre-allocation can never shrink the file underneath landed data.
    static void *ParallelWriterThread(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        ParallelState state;
        state.magic = PARALLEL_STATE_MAGIC;
        state.version = PARALLEL_STATE_VERSION;
        state.num_parts = (uint32_t)job->num_parts;
        state.reserved = 0;
        state.total_size = job->total_size;

        while (true)
        {
            ParallelPendingChunk *node = nullptr;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                while (!parallel_abort && !ParallelStopped(job) &&
                       job->total_landed < job->total_size &&
                       parallel_queue_head == nullptr &&
                       parallel_workers_remaining.load() > 0)
                    parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

                if (parallel_abort || ParallelStopped(job) || job->total_landed >= job->total_size)
                    break;
                if (parallel_queue_head == nullptr)
                    break; // no worker left and nothing queued: job stays incomplete

                // Plain FIFO: pieces may land out of order; each write is
                // self-contained at its own offset.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                if (parallel_queue_head == nullptr)
                    parallel_queue_tail = nullptr;
                parallel_queue_count--;
                // A slot just opened: workers blocked in ParallelPublish can
                // continue.
                parallel_queue_cv.notify_all();
            }

            uint64_t offset = node->offset;
            uint64_t size = node->size;

            bool wrote = false;
            {
                std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
                wrote = (FS::Seek(job->part_fd, offset) == (int64_t)offset) &&
                        ((uint64_t)FS::Write(job->part_fd, node->data, (uint32_t)size) == size);
                if (wrote && offset + size > parallel_allocated)
                    parallel_allocated = offset + size;
            }

            if (!wrote)
            {
                ParallelJobError(job, "piece at %llu: write failed: %s",
                                 (unsigned long long)offset, strerror(errno));
                free(node->data);
                free(node);
                ParallelStop();
                break;
            }

            // Within a partition pieces arrive in stream order and the queue
            // is FIFO, so the landed count is always a contiguous prefix.
            job->landed[node->part] = offset + size - node->part * job->part_size;
            job->total_landed += size;

            ParallelReportProgress(job);

            if (job->state_fd >= 0)
            {
                // Rewrite the whole sidecar; a torn write would only cost a
                // resume, never data.
                memcpy(state.landed, job->landed, sizeof(state.landed));
                FS::Seek(job->state_fd, 0);
                FS::Write(job->state_fd, &state, (uint32_t)sizeof(state));
            }

            free(node->data);
            free(node);

            // The queue just shrank: workers blocked for room can publish.
            parallel_queue_mutex.lock();
            parallel_queue_cv.notify_all();
            parallel_queue_mutex.unlock();
        }

        // Drop anything still queued so no piece buffer leaks (abort/stop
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
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
        }
        return nullptr;
    }

    // Downloads total_size bytes into "<dest>.part" through the site's
    // parallel_download_threads partitioned range streams. The part file and
    // its ".state" sidecar survive failures and cancellations so the next run
    // resumes per partition. settings supplies the worker count and retries;
    // client is only used by the single-stream fallbacks. progress_fn is an
    // optional hook for callers that track progress themselves. The pipeline
    // is a single global instance, so when another parallel download is
    // already running this waits for it - the waiting activity reports a
    // pending message - instead of racing on the shared state.
    int DownloadFileParallel(RemoteSettings *settings, RemoteClient *client, const char *src, const char *dest,
                             uint64_t total_size, ParallelProgressFn progress_fn, void *progress_arg)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";

        int num_threads = settings->parallel_download_threads;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;

        int retries = settings->transfer_retries;
        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;

        const uint64_t part_size = (total_size + (uint64_t)num_threads - 1) / (uint64_t)num_threads;

        // The pipeline is a single global instance. A second concurrent
        // parallel download queues here - its activity reports "Pending" -
        // instead of racing on the shared state or degrading to a single
        // stream. Cancelled or shut down while queued: stop quietly.
        uint64_t pipeline_wait_id = Activities::CurrentId();
        bool pending_shown = false;
        while (!parallel_job_mutex.try_lock())
        {
            if (Activities::ShutdownRequested() || Activities::IsCancelled(pipeline_wait_id))
                return 0;

            if (!pending_shown)
            {
                Activities::Message(pipeline_wait_id, lang_strings[STR_PENDING]);
                pending_shown = true;
            }
            sceKernelUsleep(250000);
        }
        std::lock_guard<std::mutex> pipeline_lock(parallel_job_mutex, std::adopt_lock);
        Activities::MessageCurrent("");

        parallel_error[0] = '\0';

        FS::MkDirs(dest_path, true);

        // Read the resume sidecar. It is only trusted when it matches the
        // current layout (magic, version, partition count, file size) and
        // the part file still holds every landed byte. A sidecar from a
        // different layout describes out-of-order data and is dropped with
        // the part file; a part file without any sidecar can only be the
        // contiguous prefix the single-stream resumable path leaves behind,
        // so it is remapped onto the current partitions instead.
        ParallelState st;
        memset(&st, 0, sizeof(st));
        bool resume = false;
        bool sidecar_present = false;
        uint64_t state_sum = 0;

        if (FS::FileExists(state_path))
        {
            sidecar_present = true;
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.num_parts == (uint32_t)num_threads &&
                        st.total_size == total_size)
                    {
                        bool valid = true;
                        uint64_t max_end = 0;
                        for (int i = 0; i < num_threads; i++)
                        {
                            uint64_t pstart = (uint64_t)i * part_size;
                            uint64_t pend = MIN(pstart + part_size, total_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            state_sum += st.landed[i];
                            if (pstart + st.landed[i] > max_end)
                                max_end = pstart + st.landed[i];
                        }

                        int64_t part_size_on_disk = FS::GetSize(part);
                        if (valid && state_sum == total_size && part_size_on_disk == (int64_t)total_size)
                        {
                            // Every piece landed before the previous run renamed
                            // it: finish the job.
                            FS::Close(fd);
                            int ret = FS::Move(part, dest_path) ? 1 : 0;
                            if (ret)
                                FS::Rm(state_path);
                            Activities::MessageCurrent("");
                            return ret;
                        }

                        resume = valid && state_sum < total_size && part_size_on_disk >= (int64_t)max_end;
                    }
                    FS::Close(fd);
                }
            }
        }

        if (!resume && !sidecar_present)
        {
            // The thread count changed since the last run (e.g. 1 -> 2). The
            // part file is a contiguous prefix from the resumable path: map
            // its landed bytes onto the new partitions, so the ones already
            // complete are skipped and only the trailing ones stream.
            int64_t on_disk = FS::GetSize(part);
            if (on_disk == (int64_t)total_size)
            {
                // A complete prefix that never got renamed: finish the job.
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            if (on_disk > 0 && (uint64_t)on_disk < total_size)
            {
                st.magic = PARALLEL_STATE_MAGIC;
                st.version = PARALLEL_STATE_VERSION;
                st.num_parts = (uint32_t)num_threads;
                st.total_size = total_size;
                for (int i = 0; i < num_threads; i++)
                {
                    uint64_t pstart = (uint64_t)i * part_size;
                    uint64_t pend = MIN(pstart + part_size, total_size);
                    uint64_t psize = pend > pstart ? pend - pstart : 0;
                    int64_t landed_here = on_disk - (int64_t)pstart;
                    st.landed[i] = landed_here > 0 ? (uint64_t)MIN((int64_t)psize, landed_here) : 0;
                    state_sum += st.landed[i];
                }

                // From here on the sidecar must exist: without it a later run
                // could not tell this file apart from out-of-order data. If
                // it cannot be written, fall through to the fresh start,
                // which discards the part file too.
                int fd = FS::Create(state_path);
                if (fd >= 0)
                {
                    FS::Write(fd, &st, (uint32_t)sizeof(ParallelState));
                    FS::Close(fd);
                    resume = true;
                }
            }
            // No part file, or one larger than the file: the fresh start
            // below discards it and begins over.
        }

        int part_fd = -1;
        if (resume)
        {
            part_fd = FS::OpenUpdate(part);
            if (part_fd < 0)
            {
                // A leftover file that cannot even be opened is discarded and
                // the download starts over.
                FS::Rm(state_path);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            FS::Rm(state_path);
            FS::Rm(part);
            memset(&st, 0, sizeof(st));

            part_fd = FS::Create(part);
            if (part_fd < 0)
            {
                // The filesystem would not hold a new file. Fall back to the
                // single-stream resumable download.
                return DownloadFileResumable(client, src, dest, total_size, retries);
            }

            // Write the zeroed state file.
            // The sidecar is required: a part file without one cannot be
            // told apart from out-of-order data by a later run, so without
            // it the parallel path is abandoned.
            st.magic = PARALLEL_STATE_MAGIC;
            st.version = PARALLEL_STATE_VERSION;
            st.num_parts = (uint32_t)num_threads;
            st.total_size = total_size;
            int fd = FS::Create(state_path);
            if (fd < 0)
            {
                FS::Close(part_fd);
                FS::Rm(part);
                return DownloadFileResumable(client, src, dest, total_size, retries);
            }
            FS::Write(fd, &st, (uint32_t)sizeof(ParallelState));
            FS::Close(fd);
        }

        int state_fd = FS::OpenUpdate(state_path);
        if (state_fd < 0)
        {
            // Same reason as above: never leave a part file whose layout
            // cannot be verified later.
            FS::Close(part_fd);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(client, src, dest, total_size, retries);
        }

        uint64_t already = resume ? state_sum : 0;

        if (already > 0)
            SetResumeMessage(already);
        else
            Activities::MessageCurrent("");

        {
            int64_t on_disk = FS::GetSize(part);
            std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
            parallel_allocated = on_disk > 0 ? (uint64_t)on_disk : 0;
        }

        parallel_abort = false;
        parallel_workers_remaining.store(num_threads);

        {
            std::lock_guard<std::mutex> lk(parallel_queue_mutex);
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
            parallel_queue_cap = (uint64_t)num_threads * PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD;
        }

        ParallelJob job;
        job.src = src;
        job.part_path = part;
        job.total_size = total_size;
        job.num_parts = (uint64_t)num_threads;
        job.part_size = part_size;
        job.total_landed = already;
        memcpy(job.landed, st.landed, sizeof(job.landed));
        job.error[0] = '\0';
        job.activity_id = Activities::CurrentId();
        job.part_fd = part_fd;
        job.state_fd = state_fd;
        job.retries = retries;
        job.settings = settings;
        job.progress_fn = progress_fn;
        job.progress_arg = progress_arg;

        ParallelReportProgress(&job);

        // One writer lands pieces as they arrive, in any order; one worker
        // per partition streams its range and publishes the pieces.
        pthread_t writer_thread;
        bool writer_ok = (pthread_create(&writer_thread, NULL, ParallelWriterThread, &job) == 0);
        if (!writer_ok)
        {
            // Without the writer nothing can be landed. Fall back to the
            // single-stream resumable download. The part file must go too:
            // pieces land out of order, so it is not a valid prefix for the
            // single-stream resume path.
            FS::Close(part_fd);
            if (state_fd >= 0)
                FS::Close(state_fd);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(client, src, dest, total_size, retries);
        }

        ParallelPartArg args[MAX_PARALLEL_DOWNLOAD_THREADS];
        pthread_t thread_ids[MAX_PARALLEL_DOWNLOAD_THREADS];
        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            args[i].job = &job;
            args[i].index = i;
            args[i].start = (uint64_t)i * part_size;
            args[i].end = MIN(args[i].start + part_size, total_size);
            args[i].resume_at = args[i].start + job.landed[i];

            // Claim the worker slot before the thread can run, so a worker
            // that fails to start is still accounted for.
            int res = pthread_create(&thread_ids[num_workers], NULL, ParallelPartThread, &args[i]);
            if (res != 0)
            {
                ParallelJobError(&job, "failed to start worker %d", i);
                parallel_workers_remaining.fetch_sub(1);
                std::lock_guard<std::mutex> lk(parallel_queue_mutex);
                parallel_queue_cv.notify_all();
                continue;
            }
            num_workers++;
        }

        // Workers stop once their partition is streamed or the job aborts;
        // the writer stops once every piece has landed, the job aborts, or no
        // worker is left to feed it.
        for (int i = 0; i < num_workers; i++)
            pthread_join(thread_ids[i], NULL);
        pthread_join(writer_thread, NULL);

        FS::Close(part_fd);
        if (state_fd >= 0)
            FS::Close(state_fd);

        bool all_done = (job.total_landed == total_size) && !ParallelStopped(&job);

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state_path);
            Activities::MessageCurrent("");
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first missing piece of each partition.
        if (job.error[0] != '\0')
            snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);
        return 0;
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    // The client is a parameter so the web server can pass its own pooled
    // connection; the native UI passes RemotePool::CurrentClient(). retries is
    // the source server's per-site transfer_retries setting.
    int DownloadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";

        // A .state sidecar means the part file came from the parallel
        // downloader: pieces land out of order and the file is pre-allocated,
        // so its size is not a resume offset. When the sidecar says every
        // partition landed, the file is really complete and only the final
        // rename is missing - finish it instead of downloading again.
        // Otherwise the pair cannot be trusted: discard both and start over.
        if (FS::FileExists(state_path))
        {
            bool complete = false;
            ParallelState st;
            memset(&st, 0, sizeof(st));
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.total_size == total_size &&
                        st.num_parts >= 1 &&
                        st.num_parts <= MAX_PARALLEL_DOWNLOAD_THREADS)
                    {
                        bool valid = true;
                        uint64_t sum = 0;
                        uint64_t side_part_size = (total_size + st.num_parts - 1) / st.num_parts;
                        for (uint32_t i = 0; i < st.num_parts; i++)
                        {
                            uint64_t pstart = (uint64_t)i * side_part_size;
                            uint64_t pend = MIN(pstart + side_part_size, total_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            sum += st.landed[i];
                        }
                        complete = valid && sum == total_size &&
                                   FS::GetSize(part) == (int64_t)total_size;
                    }
                    FS::Close(fd);
                }
            }

            if (complete)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                if (ret)
                    FS::Rm(state_path);
                Activities::MessageCurrent("");
                return ret;
            }

            FS::Rm(state_path);
            FS::Rm(part);
        }

        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;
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
                SleepUnlessStopped(1000000);
            }
        }

        return 0;
    }

    // Uploads through "<dest>.part" and resumes from the remote temporary
    // file's current size when the client supports offset writes. The partial
    // remote file is kept on failure. retries is the target server's
    // per-site transfer_retries setting.
    int UploadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries)
    {
        std::string part = PartialPath(dest);
        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;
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
                SleepUnlessStopped(1000000);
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
                return UploadFileResumable(RemotePool::CurrentClient(), src, dest, (uint64_t)local_size, remote_settings->transfer_retries);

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

        // Per-server transfer settings for the background download. The server
        // falls back to its own defaults when these are absent.
        json_object_object_add(params, "retries", json_object_new_int(remote_settings->transfer_retries));
        json_object_object_add(params, "num_of_threads", json_object_new_int(remote_settings->parallel_download_threads));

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
                if (remote_settings->parallel_download_threads > 1)
                    return DownloadFileParallel(remote_settings, RemotePool::CurrentClient(), src, dest,
                                                total_size, nullptr, nullptr);
                return DownloadFileResumable(RemotePool::CurrentClient(), src, dest, total_size, remote_settings->transfer_retries);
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
                            sprintf(status_message, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path, parallel_error);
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
                    sprintf(status_message, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path, parallel_error);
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
                    pkg_header header = {};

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
                int ret = ZipUtil::Extract(*it, target.c_str(), nullptr, nullptr, true);
                if (ret != ZipUtil::EXTRACT_RESULT_OK)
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
                int ret = ZipUtil::Extract(*it, target.c_str(), client.get(), nullptr, true);
                if (ret != ZipUtil::EXTRACT_RESULT_OK)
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
        std::string referer;

        FileHost *filehost = FileHost::getFileHost(full_url, install_pkg_url.enable_alldebrid, install_pkg_url.enable_realdebrid);
        if (!filehost->IsValidUrl())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            Windows::SetModalMode(false);
            return NULL;
        }
        full_url = filehost->GetDownloadUrl();
        referer = filehost->GetReferer();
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
        tmp_client.SetReferer(referer);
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
