#ifndef EZ_BASESERVER_H
#define EZ_BASESERVER_H

#include <string>
#include <vector>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include "http/httplib.h"
#include "clients/remote_client.h"
#include "http/httplib.h"
#include "split_file.h"
#include "common.h"

class BaseClient : public RemoteClient
{
public:
    BaseClient();
    ~BaseClient();
    int Connect(const std::string &url, const std::string &username, const std::string &password, bool send_ping=false);
    int Connect(const std::string &url, const std::string &api_key);
    int Mkdir(const std::string &path);
    int Rmdir(const std::string &path, bool recursive);
    int Size(const std::string &path, uint64_t *size);
    int Get(const std::string &outputfile, const std::string &path, uint64_t offset=0);
    int Get(SplitFile *split_file, const std::string &path, uint64_t offset=0);
    int GetRange(const std::string &path, void *buffer, uint64_t size, uint64_t offset);
    int GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset);
    int GetRange(void *fp, void *buffer, uint64_t size, uint64_t offset);
    int GetRange(void *fp, DataSink &sink, uint64_t size, uint64_t offset);
    // Streams [offset, offset + size) of path through cb as the bytes arrive,
    // over one connection. Subclasses with custom URL resolution (e.g. GitHub
    // release assets) override this and delegate to their asset client.
    int GetRangeStream(const std::string &path, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb);
    int Put(const std::string &inputfile, const std::string &path, uint64_t offset=0);
    int Rename(const std::string &src, const std::string &dst);
    int Delete(const std::string &path);
    int Copy(const std::string &from, const std::string &to);
    int Move(const std::string &from, const std::string &to);
    int Head(const std::string &path, void *buffer, uint64_t len);
    bool FileExists(const std::string &path);
    std::vector<DirEntry> ListDir(const std::string &path);
    std::string GetPath(std::string path1, std::string path2);
    std::string GetFullPath(std::string path1);
    void *Open(const std::string &path, int flags);
    void Close(void *fp);
    bool IsConnected();
    bool Ping();
    const char *LastResponse();
    int Quit();
    ClientType clientType();
    uint32_t SupportedActions();
    void SetClientPathEncoding(bool enabled);
    void SetReferer(const std::string &referer)
    {
        this->referer = referer;
        // Keep an already-connected client in sync, so the referer can be
        // set before or after Connect.
        if (client != nullptr)
        {
            httplib::Headers headers;
            if (!referer.empty())
                headers.insert(std::make_pair("Referer", referer));
            client->set_default_headers(std::move(headers));
        }
    }
    std::string GetReferer() { return this->referer; }
    bool SupportsRange(const std::string &path);
    static std::string Escape(const std::string &url);
    static std::string UnEscape(const std::string &url);

protected:
    int SetCookies(httplib::Headers &headers);

    httplib::Client *client;
    std::string base_path;
    std::string host_url;
    std::string referer;
    char response[512];
    bool connected = false;
    // Set by Size() from the server's Accept-Ranges / Content-Range reply.
    bool range_supported = false;
    std::map<std::string, std::string> cookies;
};

#endif
