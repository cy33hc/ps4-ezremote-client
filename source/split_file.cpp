#include <stdio.h>
#include <string>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <orbis/libkernel.h>

#include "common.h"
#include "split_file.h"

static const double SPLIT_FILE_READ_SPEED_WINDOW_SECS = 1.0;
static const double SPLIT_FILE_WRITE_SPEEDUP = 1.5;
static const double SPLIT_FILE_WRITE_MAX_SLEEP_SECS = 0.1;
static const long SPLIT_FILE_WRITE_STARTUP_WAIT_NSEC = 10 * 1000 * 1000; // 10ms

static double TimespecDiffSecs(const struct timespec &start, const struct timespec &end)
{
    return (end.tv_sec - start.tv_sec) + (end.tv_nsec - start.tv_nsec) / 1000000000.0;
}

SplitFile::SplitFile(const std::string &path, size_t block_size, size_t write_throttle_distance)
{
    this->block_size = block_size;
    this->path = path;
    this->complete = false;
    this->write_throttle_distance = write_throttle_distance;
    sem_init(&this->block_ready, 0, 0);
}

SplitFile::~SplitFile()
{
    for (int i = 0; i < this->file_blocks.size(); i++)
    {
        if (this->file_blocks[i] != nullptr)
        {
            if (this->file_blocks[i]->fd >= 0)
            {
                close(this->file_blocks[i]->fd);
            }
            if (this->file_blocks[i]->status != BLOCK_STATUS_DELETED)
            {
                remove(this->file_blocks[i]->block_file.c_str());
            }
            delete this->file_blocks[i];
        }
    }
    sem_destroy(&this->block_ready);
};

int SplitFile::Open()
{
    this->block_in_progress = NewBlock();
    return (block_in_progress->fd < 0);
}

size_t SplitFile::Read(char *buf, size_t buf_size, size_t offset)
{
    // One reader at a time; the provider may be called from more than one
    // HTTP connection.
    std::lock_guard<std::mutex> read_lock(this->read_mutex);

    int first_block_num, block_num;
    size_t block_offset;
    size_t remaining;
    size_t bytes_read;
    size_t total_bytes_read;
    FileBlock *block;
    int fd;
    char *p;

    first_block_num= offset / this->block_size;
    block_num = first_block_num;
    block_offset = offset % this->block_size;

    for (;;)
    {
        {
            std::lock_guard<std::mutex> lock(this->blocks_mutex);
            if (block_num < this->file_blocks.size())
            {
                FileBlock *candidate = this->file_blocks[block_num];
                if (candidate != nullptr && candidate->status != BLOCK_STATUS_NOT_EXISTS)
                    break;
            }
            else if (this->complete)
            {
                break;
            }
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        sem_timedwait(&this->block_ready, &ts);
    }

    {
        std::lock_guard<std::mutex> lock(this->blocks_mutex);
        // If complete and block_num is past the end, the requested offset is beyond EOF
        if (block_num >= this->file_blocks.size())
            return 0;

        block = this->file_blocks[block_num];
        if (block == nullptr || block->status == BLOCK_STATUS_DELETED)
        {
            return -1;
        }
    }

    if (block_offset > block->size - 1 && this->complete)
    {
        // requested offset is pass the end of split file
        return 0;
    }

    remaining = buf_size;
    bool eof = false;
    total_bytes_read = 0;
    p = buf;

    while (remaining > 0 && !eof)
    {
        fd = block->fd;
        if (fd < 0)
        {
            fd = open(block->block_file.c_str(), O_RDONLY);
            block->fd = fd;
        }

        lseek(fd, block_offset, SEEK_SET);
        bytes_read = 0;
        bool block_eof = false;
        while (bytes_read < remaining)
        {
            ssize_t n = read(fd, p + bytes_read, remaining - bytes_read);
            if (n > 0)
            {
                bytes_read += n;
                continue;
            }
            if (n == 0)
            {
                block_eof = true;
                break;
            }
            if (errno == EINTR)
                continue;
            break;
        }

        if (bytes_read == remaining)
        {
            p += bytes_read;
            total_bytes_read += bytes_read;
        }
        else
        {
            if (block_eof)
            {
                p += bytes_read;
                total_bytes_read += bytes_read;
                if (block->is_last)
                {
                    eof = true;
                    continue;
                }
            }
            else
                return -1;
        }

        remaining -= bytes_read;

        if (remaining == 0)
            continue;

        block_num++;
        block_offset = 0;

        for (;;)
        {
            {
                std::lock_guard<std::mutex> lock(this->blocks_mutex);
                if (block_num < this->file_blocks.size())
                {
                    FileBlock *candidate = this->file_blocks[block_num];
                    if (candidate != nullptr && candidate->status != BLOCK_STATUS_NOT_EXISTS)
                        break;
                }
                else if (this->complete)
                {
                    break;
                }
            }

            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            sem_timedwait(&this->block_ready, &ts);
        }

        {
            std::lock_guard<std::mutex> lock(this->blocks_mutex);
            // If complete and block_num is past the end, no more data
            if (block_num >= this->file_blocks.size())
                break;
            block = this->file_blocks[block_num];
            if (block == nullptr || block->status == BLOCK_STATUS_DELETED)
                return -1;
        }
    }

    // delete blocks before the first read offset block. Assumuption, that reads are always
    // forward and won't read previously already read blocks. For safety, keeping only current block and 2 previous blocks
    {
        std::lock_guard<std::mutex> lock(this->blocks_mutex);
        for (int j = 0; j < first_block_num - 13; j++)
        {
            if (this->file_blocks[j] != nullptr && this->file_blocks[j]->status == BLOCK_STATUS_CREATED)
            {
                if (this->file_blocks[j]->fd >= 0)
                {
                    close(this->file_blocks[j]->fd);
                    this->file_blocks[j]->fd = -1;
                }
                this->file_blocks[j]->status = BLOCK_STATUS_DELETED;
                remove(this->file_blocks[j]->block_file.c_str());
            }
        }
    }

    this->read_offset = offset + total_bytes_read;
    this->read_bytes_total += total_bytes_read;
    return total_bytes_read;
}

double SplitFile::GetReadSpeed()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    size_t total = this->read_bytes_total;

    if (!this->read_speed_sampling)
    {
        // first call: start sampling, no rate yet
        this->read_speed_sampling = true;
        this->read_speed_sample_time = now;
        this->read_speed_sample_bytes = total;
        return 0.0;
    }

    double elapsed = TimespecDiffSecs(this->read_speed_sample_time, now);
    if (elapsed < SPLIT_FILE_READ_SPEED_WINDOW_SECS)
        return this->read_speed;

    size_t bytes = (total >= this->read_speed_sample_bytes) ? total - this->read_speed_sample_bytes : 0;

    this->read_speed = bytes / elapsed;
    this->read_speed_sample_bytes = total;
    this->read_speed_sample_time = now;

    return this->read_speed;
}

size_t SplitFile::GetReadBytes()
{
    return this->read_bytes_total;
}

void SplitFile::ThrottleWrite(size_t pending_write_offset)
{
    if (this->write_throttle_distance == 0)
        return;

    for (;;)
    {
        // Close() was called: the reader is gone, do not block the writer for ever
        if (this->complete)
            return;

        size_t ahead = (pending_write_offset > this->read_offset) ? pending_write_offset - this->read_offset : 0;
        if (ahead <= this->write_throttle_distance)
        {
            // back within the allowed distance: start a new measurement
            this->write_throttle_sampling = false;
            return;
        }

        double read_speed = this->GetReadSpeed();
        if (read_speed <= 0.0)
        {
            // The reader has not started yet, wait for it instead of racing ahead
            struct timespec nap = {0, SPLIT_FILE_WRITE_STARTUP_WAIT_NSEC};
            nanosleep(&nap, NULL);
            continue;
        }

        // Bytes per second the writer is allowed to do
        double target = SPLIT_FILE_WRITE_SPEEDUP * read_speed;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        if (!this->write_throttle_sampling)
        {
            // first time over the distance: start measuring from here
            this->write_throttle_sampling = true;
            this->write_throttle_sample_time = now;
            this->write_throttle_sample_offset = pending_write_offset;
            return;
        }

        double elapsed = TimespecDiffSecs(this->write_throttle_sample_time, now);
        double written = (double)(pending_write_offset - this->write_throttle_sample_offset);
        double allowed = target * elapsed;

        if (written <= allowed)
            return;

        // Over the 2x budget: sleep for the time we are ahead by, then measure again
        double wait = (written - allowed) / target;
        if (wait > SPLIT_FILE_WRITE_MAX_SLEEP_SECS)
            wait = SPLIT_FILE_WRITE_MAX_SLEEP_SECS;

        struct timespec nap;
        nap.tv_sec = (time_t)wait;
        nap.tv_nsec = (long)((wait - (double)nap.tv_sec) * 1000000000.0);
        nanosleep(&nap, NULL);

        clock_gettime(CLOCK_MONOTONIC, &this->write_throttle_sample_time);
        this->write_throttle_sample_offset = pending_write_offset;
    }
}

ssize_t SplitFile::Write(char *buf, size_t buf_size)
{
    size_t bytes_written = 0;
    size_t block_space_remaining;
    size_t bytes_to_write;

    char *p = buf;
    ssize_t total_bytes_written = 0;
    size_t remaining_to_write = buf_size;

    if (this->IsClosed())
        return -1;

    while (remaining_to_write > 0 && !this->complete)
    {
        // Do not let the writer run away from the reader
        this->ThrottleWrite(this->write_offset + total_bytes_written);

        block_space_remaining = this->block_size - block_in_progress->size;
        bytes_to_write = MIN(remaining_to_write, block_space_remaining);

        bytes_written = 0;
        while (bytes_written < bytes_to_write)
        {
            ssize_t n = write(block_in_progress->fd, p + bytes_written, bytes_to_write - bytes_written);
            if (n > 0)
            {
                bytes_written += n;
                continue;
            }
            if (n == 0)
                break;
            if (errno == EINTR)
                continue;
            break;
        }
        block_in_progress->size += bytes_written;
        total_bytes_written += bytes_written;
        remaining_to_write -= bytes_written;
        block_space_remaining -= bytes_written;
        p += bytes_written;

        // error if bytes_to_write != bytes_written
        if (bytes_written != bytes_to_write)
        {
            break;
        }

        if (block_space_remaining == 0)
        {
            close(block_in_progress->fd);
            block_in_progress->fd = -1;
            block_in_progress->status = BLOCK_STATUS_CREATED;
            {
                std::lock_guard<std::mutex> lock(this->blocks_mutex);
                this->file_blocks.push_back(block_in_progress);
            }

            sem_post(&this->block_ready);

            block_in_progress = NewBlock();
        }
    }
    this->write_offset += total_bytes_written;

    return total_bytes_written;
}

int SplitFile::Close()
{
    if (this->complete)
        return 0;

    this->complete = true;

    if (block_in_progress->fd >= 0)
    {
        close(block_in_progress->fd);
        block_in_progress->fd = -1;
    }
    block_in_progress->status = BLOCK_STATUS_CREATED;
    block_in_progress->is_last = true;
    {
        std::lock_guard<std::mutex> lock(this->blocks_mutex);
        this->file_blocks.push_back(block_in_progress);
    }
    sem_post(&this->block_ready);

    // Wait until file is fully read, if file isn't full read
    // in 5 mins then go ahead and delete all file chunks
    int retries = 10;
    size_t prev_read_offset = 0;
    while (this->read_offset != this->write_offset && retries > 0)
    {
        if (prev_read_offset == this->read_offset)
            retries--;
        prev_read_offset = this->read_offset;
        sceKernelUsleep(1000000);
    }
    sceKernelUsleep(5000000);

    for (size_t j = 0; j < this->file_blocks.size(); j++)
    {
        if (this->file_blocks[j] != nullptr && this->file_blocks[j]->status == BLOCK_STATUS_CREATED)
        {
            remove(this->file_blocks[j]->block_file.c_str());
        }
    }
    return 0;
}

bool SplitFile::IsClosed()
{
    return this->complete;
}

FileBlock *SplitFile::NewBlock()
{
    FileBlock *block = new FileBlock{};

    block->is_last = false;
    block->size = 0;
    block->block_file = this->path + "." + std::to_string(this->file_blocks.size());
    block->fd = open(block->block_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

    return block;
}
