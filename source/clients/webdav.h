#ifndef EZ_WEBDAV_H
#define EZ_WEBDAV_H

#include <string>
#include <vector>
#include "http/httplib.h"
#include "clients/baseclient.h"
#include "clients/remote_client.h"
#include "common.h"

class WebDAVClient : public BaseClient
{
public:
    int Connect(const std::string &url, const std::string &user, const std::string &pass, bool send_ping=false);
    int Mkdir(const std::string &path);
    int Rmdir(const std::string &path, bool recursive);
    bool RecursiveDeleteIsAtomic() { return true; }
    int Rename(const std::string &src, const std::string &dst);
    int Delete(const std::string &path);
    int Copy(const std::string &from, const std::string &to);
    int Move(const std::string &from, const std::string &to);
    int Put(const std::string &inputfile, const std::string &path, uint64_t offset = 0);
    int Size(const std::string &path, uint64_t *size);
    std::vector<DirEntry> ListDir(const std::string &path);
    ClientType clientType();
    uint32_t SupportedActions();
    bool SupportsRange(const std::string &path);
    bool SupportsResumeUpload(const std::string &path);
    static std::string GetHttpUrl(std::string url);

private:
    Result PropFind(const std::string &path, int depth);
    // Uploads the tail of a local file with PATCH + Content-Range so an
    // interrupted upload can resume onto a remote .part file. Returns -1 when
    // the server rejects partial uploads, so callers do not retry.
    int PatchUpload(const std::string &inputfile, const std::string &path, uint64_t offset);
};

#endif
