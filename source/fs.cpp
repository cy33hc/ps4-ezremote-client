#include "fs.h"
#include "activity.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <stdio.h>
#include <unistd.h>
#include <vector>

#include "util.h"
#include "lang.h"
#include "system.h"
#include "ui_state.h"

namespace FS
{
    int hasEndSlash(const char *path)
    {
        return path[strlen(path) - 1] == '/';
    }

    void MkDirs(const std::string &ppath, bool prev)
    {
        std::string path = ppath;
        if (!prev)
        {
            path.push_back('/');
        }
        auto ptr = path.begin();
        while (true)
        {
            ptr = std::find(ptr, path.end(), '/');
            if (ptr == path.end())
                break;

            char last = *ptr;
            *ptr = 0;
            int err = mkdir(path.c_str(), 0777);
            *ptr = last;
            ++ptr;
        }
    }

    void Rm(const std::string &file)
    {
        remove(file.c_str());
    }

    void RmDir(const std::string &path)
    {
        rmdir(path.c_str());
    }

    int64_t GetSize(const std::string &path)
    {
        struct stat file_stat = {0};
        int err = stat(path.c_str(), &file_stat);
        if (err < 0)
        {
            return -1;
        }
        return file_stat.st_size;
    }

    bool FileExists(const std::string &path)
    {
        struct stat file_stat = {0};
        return (stat(path.c_str(), std::addressof(file_stat)) == 0 && S_ISREG(file_stat.st_mode));
    }

    bool FolderExists(const std::string &path)
    {
        struct stat dir_stat = {0};
        return (stat(path.c_str(), &dir_stat) == 0);
    }

    int IsFolder(const std::string &path)
    {
        struct stat dir_stat = {0};
        if (stat(path.c_str(), &dir_stat) != 0)
            return -1;
        if (S_ISDIR(dir_stat.st_mode))
            return 1;
        return 0;
    }

    void Rename(const std::string &from, const std::string &to)
    {
        int res = rename(from.c_str(), to.c_str());
    }

    int Create(const std::string &path)
    {
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

        return fd;
    }

    int OpenRW(const std::string &path)
    {
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
        return fd;
    }

    int OpenUpdate(const std::string &path)
    {
        // No O_TRUNC: the caller keeps the existing content and grows or
        // rewrites it in place.
        int fd = open(path.c_str(), O_RDWR, 0666);
        return fd;
    }

    int OpenRead(const std::string &path)
    {
        int fd = open(path.c_str(), O_RDONLY);
        return fd;
    }

    int Append(const std::string &path)
    {
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
        return fd;
    }

    int64_t Seek(int f, uint64_t offset)
    {
        auto const pos = lseek(f, (off_t)offset, SEEK_SET);
        return pos;
    }

    int Read(int f, void *buffer, uint32_t size)
    {
        size_t total = 0;
        size_t remaining = size;
        char *buf = static_cast<char *>(buffer);
        while (total < remaining)
        {
            ssize_t n = read(f, buf + total, remaining - total);
            if (n > 0)
            {
                total += n;
                continue;
            }
            if (n == 0)
                break;
            if (errno == EINTR)
                continue;
            break;
        }
        return (int)total;
    }

    int Write(int f, const void *buffer, uint32_t size)
    {
        size_t total = 0;
        size_t remaining = size;
        const char *buf = static_cast<const char *>(buffer);
        while (total < remaining)
        {
            ssize_t n = write(f, buf + total, remaining - total);
            if (n > 0)
            {
                total += n;
                continue;
            }
            if (n == 0)
                break;
            if (errno == EINTR)
                continue;
            break;
        }
        return (int)total;
    }

    int SetSize(const std::string &path, uint64_t size)
    {
        // POSIX truncate(): growing zero-fills the new tail, shrinking drops
        // it. The parallel downloader only ever calls this to grow the .part
        // file up to a partition's start offset.
        return truncate(path.c_str(), (off_t)size);
    }

    void Close(int fd)
    {
        int err = close(fd);
    }

    std::vector<char> Load(const std::string &path)
    {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return std::vector<char>(0);
        const auto size = GetSize(path);
        std::vector<char> data(size);

        const auto read = Read(fd, data.data(), (uint32_t)data.size());
        close(fd);
        if (read < 0)
            return std::vector<char>(0);

        data.resize(read+1);
        data[data.size()-1]=0;
        return data;
    }

    bool LoadText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return false;

        lines->clear();

        char buffer[1024];
        int bytes_read;
        std::vector<char> line = std::vector<char>(0);
        do
        {
            bytes_read = Read(fd, buffer, 1024);
            if (bytes_read < 0)
            {
                close(fd);
                return false;
            }

            for (int i = 0; i < bytes_read; i++)
            {
                if (buffer[i] != '\r' && buffer[i] != '\n')
                {
                    line.push_back(buffer[i]);
                }
                else
                {
                    lines->push_back(std::string(line.data(), line.size()));
                    line = std::vector<char>(0);
                    if (buffer[i] == '\r' && buffer[i+1] == '\n')
                        i++;
                }
            }
        } while (bytes_read == 1024);
        if (line.size()>0)
            lines->push_back(std::string(line.data(), line.size()));
 
        close(fd);
        if (lines->size() == 0)
            lines->push_back("");
        return true;
    }

    bool SaveText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = OpenRW(path);
        if (fd < 0)
            return false;

        char nl[1] = {'\n'};
        for (int i=0; i < lines->size(); i++)
        {
            Write(fd, lines->at(i).c_str(), (uint32_t)lines->at(i).length());
            Write(fd, nl, 1);
        }

        close(fd);

        return true;
    }

    bool Save(const std::string &path, const void *data, uint32_t size)
    {
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
        if (fd < 0)
            return false;

        const char *data8 = static_cast<const char *>(data);
        while (size != 0)
        {
            int written = Write(fd, data8, size);
            if (written <= 0)
            {
                close(fd);
                return false;
            }
            data8 += written;
            size -= written;
        }
        close(fd);
        return true;
    }

    std::vector<DirEntry> ListDir(const std::string &ppath, int *err)
    {
        std::vector<DirEntry> out;
        DirEntry entry;
        std::string path = ppath;

        memset(&entry, 0, sizeof(DirEntry));
        sprintf(entry.directory, "%s", path.c_str());
        sprintf(entry.name, "..");
        sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
        sprintf(entry.path, "%s", path.c_str());
        entry.file_size = 0;
        entry.isDir = true;
        entry.selectable = false;
        sprintf(entry.rights, "%s", "rwxrwxrwx");
        out.push_back(entry);

        DIR *fd = opendir(path.c_str());
        *err = 0;
        if (fd == NULL)
        {
            *err = 1;
            return out;
        }

        while (true)
        {
            struct dirent *dirent;
            DirEntry entry;
            dirent = readdir(fd);
            if (dirent == NULL)
            {
                closedir(fd);
                fd = NULL;
                return out;
            }
            else
            {
                if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
                {
                    continue;
                }

                snprintf(entry.directory, 512, "%s", path.c_str());
                snprintf(entry.name, 256, "%s", dirent->d_name);
                entry.selectable = true;

                if (hasEndSlash(path.c_str()))
                {
                    sprintf(entry.path, "%s%s", path.c_str(), dirent->d_name);
                }
                else
                {
                    sprintf(entry.path, "%s/%s", path.c_str(), dirent->d_name);
                }
                struct stat file_stat = {0};
                stat(entry.path, &file_stat);
                struct tm tm = *localtime(&file_stat.st_mtim.tv_sec);

                OrbisDateTime gmt;
                OrbisDateTime lt;

                gmt.day = tm.tm_mday;
                gmt.month = tm.tm_mon + 1;
                gmt.year = tm.tm_year + 1900;
                gmt.hour = tm.tm_hour;
                gmt.minute = tm.tm_min;
                gmt.second = tm.tm_sec;

                convertUtcToLocalTime(&gmt, &lt);

                entry.modified.day = lt.day;
                entry.modified.month = lt.month;
                entry.modified.year = lt.year;
                entry.modified.hours = lt.hour;
                entry.modified.minutes = lt.minute;
                entry.modified.seconds = lt.second;
                entry.file_size = file_stat.st_size;

                for (int i = 0; i < 9; i++)
                    entry.rights[i] = (file_stat.st_mode & (S_IRUSR >> i)) ? "rwx"[i % 3] : '-';
                entry.rights[9] = '\0';
               
                if (dirent->d_type & DT_DIR)
                {
                    entry.isDir = true;
                    entry.file_size = 0;
                    sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
                }
                else
                {
                    if (entry.file_size < 1024)
                    {
                        sprintf(entry.display_size, "%luB", entry.file_size);
                    }
                    else if (entry.file_size < 1024 * 1024)
                    {
                        sprintf(entry.display_size, "%.2fKB", entry.file_size * 1.0f / 1024);
                    }
                    else if (entry.file_size < 1024 * 1024 * 1024)
                    {
                        sprintf(entry.display_size, "%.2fMB", entry.file_size * 1.0f / (1024 * 1024));
                    }
                    else
                    {
                        sprintf(entry.display_size, "%.2fGB", entry.file_size * 1.0f / (1024 * 1024 * 1024));
                    }
                    entry.isDir = false;
                }
                out.push_back(entry);
            }
        }
        closedir(fd);
        fd = NULL;

        return out;
    }

    std::vector<std::string> ListFiles(const std::string &path)
    {
        DIR *fd = opendir(path.c_str());
        if (fd == NULL)
            return std::vector<std::string>(0);

        std::vector<std::string> out;
        while (true)
        {
            struct dirent *dirent;
            dirent = readdir(fd);
            if (dirent == NULL)
            {
                closedir(fd);
                return out;
            }

            if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
            {
                continue;
            }

            if (dirent->d_type & DT_DIR)
            {
                std::vector<std::string> files = FS::ListFiles(path + "/" + dirent->d_name);
                for (std::vector<std::string>::iterator it = files.begin(); it != files.end();)
                {
                    out.push_back(std::string(dirent->d_name) + "/" + *it);
                    ++it;
                }
            }
            else
            {
                out.push_back(dirent->d_name);
            }
        }
        closedir(fd);
        return out;
    }

    int RmRecursive(const std::string &path)
    {
        if (Activities::Stopped())
            return 0;

        DIR *dfd = opendir(path.c_str());
        if (dfd != NULL)
        {
            struct dirent *dir = NULL;
            do
            {
                dir = readdir(dfd);
                if (dir == NULL || strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
                {
                    continue;
                }

                char new_path[512];
                snprintf(new_path, 512, "%s%s%s", path.c_str(), hasEndSlash(path.c_str()) ? "" : "/", dir->d_name);

                bool is_dir = (dir->d_type & DT_DIR) != 0;
                if (dir->d_type == DT_UNKNOWN)
                {
                    struct stat st;
                    if (stat(new_path, &st) == 0 && S_ISDIR(st.st_mode))
                        is_dir = true;
                }

                if (is_dir)
                {
                    int ret = RmRecursive(new_path);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], new_path);
                        closedir(dfd);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETING], new_path);
                    int ret = remove(new_path);
                    if (ret < 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], new_path);
                        closedir(dfd);
                        return ret;
                    }
                }
            } while (dir != NULL && !Activities::Stopped());

            closedir(dfd);

            if (Activities::Stopped())
                return 0;

            int ret = rmdir(path.c_str());
            if (ret < 0)
            {
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], path.c_str());
                return ret;
            }
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        }
        else
        {
            int ret = remove(path.c_str());
            if (ret < 0)
            {
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], path.c_str());
                return ret;
            }
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        }

        return 1;
    }

    std::string GetPath(const std::string &ppath1, const std::string &ppath2)
    {
        std::string path1 = ppath1;
        std::string path2 = ppath2;
        path2 = Util::Rtrim(Util::Trim(path2, " "), "/");
        return path1 + "/" + path2;
    }

    int Head(const std::string &path, void *buffer, uint16_t len)
    {
        int file = OpenRead(path);
        if (file < 0)
            return 0;
        int ret = Read(file, buffer, len);
        if (ret != len)
        {
            Close(file);
            return 0;
        }
        Close(file);
        return 1;
    }

    bool Copy(const std::string &from, const std::string &to)
    {
        return Copy(from, to, nullptr);
    }

    bool Copy(const std::string &from, const std::string &to, bool (*cancelled)())
    {
        MkDirs(to, true);
        if (from.compare(to) == 0)
            return true;

        int src = open(from.c_str(), O_RDONLY);
        if (src < 0)
        {
            return false;
        }

        struct stat file_stat = {0};
        if (stat(from.c_str(), &file_stat) != 0)
        {
            close(src);
            return false;
        }

        uint64_t total_size = file_stat.st_size;

        int dest = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (dest < 0)
        {
            close(src);
            return false;
        }

        int bytes_read = 0;
        uint64_t copied = 0;
        const size_t buf_size = 0x10000;
        unsigned char *buf = new unsigned char[buf_size];

        do
        {
            bytes_read = Read(src, buf, (uint32_t)buf_size);
            if (bytes_read < 0)
            {
                delete[] buf;
                close(src);
                close(dest);
                return false;
            }

            int bytes_written = Write(dest, buf, (uint32_t)bytes_read);
            if (bytes_written != bytes_read)
            {
                delete[] buf;
                close(src);
                close(dest);
                return false;
            }

            copied += bytes_read;
            Activities::ProgressCurrent(copied, total_size);

            if (cancelled != nullptr && cancelled())
            {
                delete[] buf;
                close(src);
                close(dest);
                // Like Explorer: keep what was copied so far, drop the rest.
                return false;
            }
        } while (copied < total_size);

        delete[] buf;
        close(src);
        close(dest);
        return true;
    }

    bool Move(const std::string &from, const std::string &to)
    {
        return Move(from, to, nullptr);
    }

    bool Move(const std::string &from, const std::string &to, bool (*cancelled)())
    {
        if (from.compare(to) == 0)
            return true;

        errno = 0;
        int ret = rename(from.c_str(), to.c_str());
        if (ret == 0)
            return true;

        if (errno != EXDEV && errno != EEXIST)
            return true;

        // Different filesystem: copy, then drop the source. A cancel leaves the
        // source untouched and only abandons the destination copy.
        if (cancelled != nullptr && cancelled())
            return false;

        bool res = Copy(from, to, cancelled);
        if (!res)
            return false;

        Rm(from);
        return true;
    }
}
