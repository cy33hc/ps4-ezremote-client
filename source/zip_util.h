#ifndef EZ_ZIP_UTIL_H
#define EZ_ZIP_UTIL_H

#include <string.h>
#include <stdlib.h>
#include <minizip/unzip.h>
#include <minizip/zip.h>
#include <archive.h>
#include <archive_entry.h>
#include "common.h"
#include "fs.h"

#ifdef EZREMOTE_HEADLESS_APP
// Keep archive buffers small in the daemon; the default 20 MiB does not fit
// comfortably in the headless app's heap during package installs.
#define ARCHIVE_TRANSFER_SIZE (512 * 1024)
#else
#define ARCHIVE_TRANSFER_SIZE 20971520
#endif

static uint8_t MAGIC_ZIP_1[4] = {0x50, 0x4B, 0x03, 0x04};
static uint8_t MAGIC_ZIP_2[4] = {0x50, 0x4B, 0x05, 0x06};
static uint8_t MAGIC_ZIP_3[4] = {0x50, 0x4B, 0x07, 0x08};

static uint8_t MAGIC_7Z_1[6] = {0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C};

static uint8_t MAGIC_RAR_1[7] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00};
static uint8_t MAGIC_RAR_2[8] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00};

enum CompressFileType {
    COMPRESS_FILE_TYPE_7Z,
    COMPRESS_FILE_TYPE_ZIP,
    COMPRESS_FILE_TYPE_RAR,
    COMPRESS_FILE_TYPE_UNKNOWN
};

struct RemoteArchiveData
{
    void *fp;
    std::string path;
    ssize_t size;
    ssize_t offset;
    uint8_t buf[ARCHIVE_TRANSFER_SIZE];
    RemoteClient *client;
    // True while the archive feeds an extraction activity. The package-install
    // path keeps it false: its progress belongs to the BGFT task, and archive
    // offsets (a different scale, plus seek/skip jumps without transfers)
    // would pollute the install activity's progress and speed.
    bool report_progress;
};

struct ArchiveEntry
{
    struct archive *archive;
    struct archive_entry *entry;
    std::string filename;
    size_t filesize;
    RemoteArchiveData *client_data;
};

namespace ZipUtil
{
    enum ExtractResult
    {
        EXTRACT_RESULT_FAILED = 0,
        EXTRACT_RESULT_OK = 1,
        EXTRACT_RESULT_UNSUPPORTED = -1,
        EXTRACT_RESULT_PASSWORD_REQUIRED = -2,
        EXTRACT_RESULT_BAD_PASSWORD = -3
    };

    int ZipAddPath(zipFile zf, const std::string &path, int filename_start, int level);
    int Extract(const DirEntry &file, const std::string &dir, RemoteClient *client = nullptr, const char *password = nullptr, bool allow_passphrase_prompt = false);
    ArchiveEntry *GetPackageEntry(const std::string &zip_file, RemoteClient *client = nullptr);
    ArchiveEntry *GetNextPackageEntry(ArchiveEntry *archive_entry);
}
#endif
