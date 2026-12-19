#ifndef EZ_FS_H
#define EZ_FS_H

#pragma once
#include <string.h>
#include <string>
#include <vector>
#include <cstdint>

#include "common.h"

#define MAX_PATH_LENGTH 1024

namespace FS
{
    std::string GetPath(const std::string &path1, const std::string &path2);

    void MkDirs(const std::string &path, bool prev = false);

    void Rm(const std::string &file);
    void RmDir(const std::string &path);
    int RmRecursive(const std::string &path);

    int64_t GetSize(const std::string &path);

    bool FileExists(const std::string &path);
    bool FolderExists(const std::string &path);
    int IsFolder(const std::string &path);

    void Rename(const std::string &from, const std::string &to);

    bool Copy(const std::string &from, const std::string &to);
    // Same, but abandons the copy when cancelled() returns true. The partial
    // file is left in place, matching what Windows Explorer does.
    bool Copy(const std::string &from, const std::string &to, bool (*cancelled)());

    bool Move(const std::string &from, const std::string &to);
    // Same, but a cross-device move can be cancelled: only the destination
    // copy is abandoned, the source is removed only once the copy finished.
    bool Move(const std::string &from, const std::string &to, bool (*cancelled)());

    // creates file (if it exists, truncates size to 0)
    int Create(const std::string &path);

    // open existing file in read/write, fails if file does not exist
    int OpenRW(const std::string &path);

    // open existing file in read/write without truncating it, fails if the
    // file does not exist; used where a partial file must be kept and grown
    // in place (e.g. the parallel downloader's .part resume).
    int OpenUpdate(const std::string &path);

    // open existing file in read/write, fails if file does not exist
    int OpenRead(const std::string &path);

    // open file for writing, next write will append data to end of it
    int Append(const std::string &path);

    void Close(int f);

    int64_t Seek(int f, uint64_t offset);
    int Read(int f, void *buffer, uint32_t size);
    int Write(int f, const void *buffer, uint32_t size);

    // Resize a file in place: grows it (zero-filled) or shrinks it. The
    // parallel downloader's staggered pre-allocation only ever grows the
    // .part file with this, so landed data can never be cut off.
    int SetSize(const std::string &path, uint64_t size);

    std::vector<char> Load(const std::string &path);
    bool LoadText(std::vector<std::string> *lines, const std::string &path);
    bool SaveText(std::vector<std::string> *lines, const std::string &path);

    bool Save(const std::string &path, const void *data, uint32_t size);

    std::vector<std::string> ListFiles(const std::string &path);
    std::vector<DirEntry> ListDir(const std::string &path, int *err);

    int hasEndSlash(const char *path);

    int Head(const std::string &path, void* buffer, uint16_t len);
}

#endif
