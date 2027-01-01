#include <fstream>
#include <curl/curl.h>
#include "common.h"
#include "activity.h"
#include "clients/remote_client.h"
#include "clients/baseclient.h"
#include "lang.h"
#include "util.h"
#include "ui_state.h"

using httplib::Client;
using httplib::DataSink;
using httplib::Headers;
using httplib::Result;

BaseClient::BaseClient(){};

BaseClient::~BaseClient()
{
    if (client != nullptr)
        delete client;
};

int BaseClient::SetCookies(Headers &headers)
{
    if (this->cookies.size() > 0)
    {
        std::string cookie;
        for (std::map<std::string, std::string>::iterator it = this->cookies.begin(); it != this->cookies.end();)
        {
            cookie.append(it->first).append("=").append(it->second);
            if (std::next(it, 1) != this->cookies.end())
            {
                cookie.append("; ");
            }
            ++it;
        }
        headers.emplace("Cookie", cookie);
    }

    return 1;
}

int BaseClient::Connect(const std::string &url, const std::string &username, const std::string &password, bool send_ping)
{
    this->host_url = url;
    size_t scheme_pos = url.find("://");
    size_t root_pos = url.find("/", scheme_pos + 3);
    if (root_pos != std::string::npos)
    {
        this->host_url = url.substr(0, root_pos);
        this->base_path = url.substr(root_pos);
    }

    // Default the referer to the connected server's origin unless the caller
    // has already set one explicitly.
    if (this->referer.empty())
        this->referer = this->host_url;

    client = new httplib::Client(this->host_url);
    if (username.length() > 0)
        client->set_basic_auth(username, password);
    client->set_keep_alive(true);
    client->set_follow_location(true);
    client->set_connection_timeout(30);
    client->set_read_timeout(30);
    client->enable_server_certificate_verification(false);
    if (!this->referer.empty())
        client->set_default_headers({{"Referer", this->referer}});

    if (!send_ping)
        this->connected = true;
    else if (Ping())
        this->connected = true;

    return 1;
}

int BaseClient::Connect(const std::string &url, const std::string &api_key)
{
    std::string scheme_host_port = url;
    size_t scheme_pos = url.find("://");
    size_t root_pos = url.find("/", scheme_pos + 3);
    if (root_pos != std::string::npos)
    {
        scheme_host_port = url.substr(0, root_pos);
        this->base_path = url.substr(root_pos);
    }

    // Default the referer to the connected server's origin unless the caller
    // has already set one explicitly.
    if (this->referer.empty())
        this->referer = scheme_host_port;

    client = new httplib::Client(scheme_host_port);
    if (api_key.length() > 0)
        client->set_bearer_token_auth(api_key);
    client->set_keep_alive(true);
    client->set_follow_location(true);
    client->set_connection_timeout(30);
    client->set_read_timeout(30);
    client->enable_server_certificate_verification(false);
    if (!this->referer.empty())
        client->set_default_headers({{"Referer", this->referer}});
    if (Ping())
        this->connected = true;
    return 1;
}

int BaseClient::Mkdir(const std::string &path)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Rmdir(const std::string &path, bool recursive)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Size(const std::string &path, uint64_t *size)
{
    Headers headers;
    SetCookies(headers);
    range_supported = false;

    if (auto res = client->Head(GetFullPath(path), headers))
    {
        if (HTTP_SUCCESS(res->status))
        {
            std::string content_length = res->get_header_value("Content-Length");
            if (content_length.length() > 0)
                *size = atoll(content_length.c_str());

            std::string accept_ranges = res->get_header_value("Accept-Ranges");
            if (accept_ranges.find("bytes") != std::string::npos)
                range_supported = true;

            return 1;
        }
        else if (res->status == 405)// Server doesn't support HEAD request. Try get range with 0 bytes and grab size from the response header
             // example: Content-Range: bytes 0-10/4372785
        {
            Headers headers = {{"Range", "bytes=0-1"}};
            SetCookies(headers);

            if (auto range_res = client->Get(GetFullPath(path), headers))
            {
                if (HTTP_SUCCESS(range_res->status))
                {
                    if (range_res->has_header("Content-Range"))
                    {
                        std::string range = range_res->get_header_value("Content-Range");
                        std::vector<std::string> range_parts = Util::Split(range, "/");
                        if (range_parts.size() == 2)
                        {
                            *size = atoll(range_parts[1].c_str());
                            // A Content-Range reply means the server honours
                            // Range requests, so downloads can resume.
                            range_supported = true;
                            return 1;
                        }
                    }
                }
            }
        }
        else
        {
            sprintf(this->response, "%d - %s", res->status, detail::status_message(res->status));
        }
    }
    else
    {
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    }
    return 0;
}

bool BaseClient::SupportsRange(const std::string &path)
{
    // Filled in by Size(), which the resumable download path calls first.
    return range_supported;
}

int BaseClient::Get(const std::string &outputfile, const std::string &path, uint64_t offset)
{
    // A cancel requested before the transfer starts stops it here, instead
    // of after the blocking size lookup below.
    if (Activities::Stopped())
        return 0;

    uint64_t transfer_total = 0;
    if (Size(path, &transfer_total))
        SetTotalBytes(transfer_total);

    // Resuming appends to the existing .part file and asks for the tail with
    // a Range request.
    std::ofstream file_stream(outputfile, offset > 0 ? (std::ios::binary | std::ios::app) : std::ios::binary);
    ResetTransferredBytes();
    if (offset > 0)
        SetTransferredBytes(offset);

    Headers headers;
    SetCookies(headers);
    if (offset > 0)
    {
        char range_header[64];
        snprintf(range_header, sizeof(range_header), "bytes=%llu-", (unsigned long long)offset);
        headers.emplace("Range", range_header);
    }

    /* Rejecting here cancels the request before the body is read, so a server
     * that ignores the Range header cannot append a duplicated prefix to the
     * partial file; the caller keeps the .part file and can retry. */
    bool range_rejected = false;
    if (auto res = client->Get(GetFullPath(path), headers,
                               [&](const httplib::Response &response)
                               {
                                   if (offset > 0 && response.status != 206)
                                   {
                                       range_rejected = true;
                                       return false;
                                   }
                                   if (response.status == 206)
                                   {
                                       /* Make sure the server returned the range we asked for */
                                       std::string content_range = response.get_header_value("Content-Range");
                                       unsigned long long start = 0, end = 0;
                                       if (sscanf(content_range.c_str(), "bytes %llu-%llu", &start, &end) == 2 && start != offset)
                                       {
                                           range_rejected = true;
                                           return false;
                                       }
                                   }
                                   return true;
                               },
                               [&](const char *data, size_t data_length)
                               {
                                   file_stream.write(data, data_length);
                                   AddTransferredBytes(data_length);
                                   Activities::ProgressCurrent(TransferredBytes(), TotalBytes());
                                   return !Activities::Stopped();
                               }))
    {
        file_stream.close();
        return 1;
    }
    else
    {
        if (range_rejected)
            sprintf(this->response, "%s", lang_strings[STR_FAIL_DOWNLOAD_MSG]);
        else
            sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    }
    return 0;
}

int BaseClient::Get(SplitFile *split_file, const std::string &path, uint64_t offset)
{
    Headers headers;
    SetCookies(headers);

    if (auto res = client->Get(GetFullPath(path), headers,
                               [&](const char *data, size_t data_length)
                               {
                                   if (!split_file->IsClosed() && !Activities::Stopped())
                                   {
                                        split_file->Write((char*)data, data_length);
                                        return true;
                                   }
                                   else
                                        return false;
                               }))
    {
        return 1;
    }
    else
    {
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    }
    return 0;
}

int BaseClient::GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset)
{
    char range_header[64];
    sprintf(range_header, "bytes=%lu-%lu", offset, offset + size - 1);
    Headers headers = {{"Range", range_header}};
    SetCookies(headers);

    size_t written = 0;
    bool can_serve = true;

    auto res = client->Get(GetFullPath(path), headers,
                           [&](const httplib::Response &response)
                           {
                               if (response.status == 206)
                               {
                                   /* Make sure the server returned the range we asked for */
                                   std::string content_range = response.get_header_value("Content-Range");
                                   unsigned long long start = 0, end = 0;
                                   if (sscanf(content_range.c_str(), "bytes %llu-%llu", &start, &end) == 2 && start != offset)
                                   {
                                       can_serve = false;
                                       return false;
                                   }
                               }
                               else if (offset != 0)
                               {
                                   /* The server ignored the Range header and sent the file from
                                    * the start, so a non-zero offset cannot be served from it. */
                                   can_serve = false;
                                   return false;
                               }
                               return true;
                           },
                           [&](const char *data, size_t data_length)
                           {
                               if (!can_serve || Activities::Stopped())
                                   return false;

                               size_t copy = MIN(data_length, (size_t)(size - written));
                               if (copy > 0 && !sink.write(data, copy))
                               {
                                   can_serve = false;
                                   return false;
                               }
                               written += copy;

                               /* Stop as soon as the requested range has been received */
                               return written < size;
                           });

    if (written == size)
        return 1;

    if (!res)
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());

    return 0;
}

int BaseClient::GetRange(const std::string &path, void *buffer, uint64_t size, uint64_t offset)
{
    char range_header[64];
    sprintf(range_header, "bytes=%lu-%lu", offset, offset + size - 1);
    Headers headers = {{"Range", range_header}};
    SetCookies(headers);

    unsigned char *out = (unsigned char *)buffer;
    size_t copied = 0;
    bool can_serve = true;

    /* Write straight into the caller's buffer instead of buffering the whole
     * response body in memory first. */
    auto res = client->Get(GetFullPath(path), headers,
                           [&](const httplib::Response &response)
                           {
                               if (response.status == 206)
                               {
                                   /* Make sure the server returned the range we asked for */
                                   std::string content_range = response.get_header_value("Content-Range");
                                   unsigned long long start = 0, end = 0;
                                   if (sscanf(content_range.c_str(), "bytes %llu-%llu", &start, &end) == 2 && start != offset)
                                   {
                                       can_serve = false;
                                       return false;
                                   }
                               }
                               else if (offset != 0)
                               {
                                   /* The server ignored the Range header and sent the file from
                                    * the start, so a non-zero offset cannot be served from it. */
                                   can_serve = false;
                                   return false;
                               }
                               return true;
                           },
                           [&](const char *data, size_t data_length)
                           {
                               if (!can_serve || Activities::Stopped())
                                   return false;

                               size_t copy = MIN(data_length, (size_t)(size - copied));
                               memcpy(out + copied, data, copy);
                               copied += copy;

                               /* Stop as soon as the requested range has been received */
                               return copied < size;
                           });

    if (copied == size)
        return 1;

    if (!res)
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());

    return 0;
}

int BaseClient::Put(const std::string &inputfile, const std::string &path, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Rename(const std::string &src, const std::string &dst)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Delete(const std::string &path)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Copy(const std::string &from, const std::string &to)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Move(const std::string &from, const std::string &to)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Head(const std::string &path, void *buffer, uint64_t len)
{
    char range_header[64];
    sprintf(range_header, "bytes=%lu-%lu", 0L, len - 1);
    Headers headers = {{"Range", range_header}};
    SetCookies(headers);

    size_t bytes_read = 0;
    std::vector<char> body;
    if (auto res = client->Get(GetFullPath(path), headers,
                               [&](const char *data, size_t data_length)
                               {
                                   body.insert(body.end(), data, data + data_length);
                                   bytes_read += data_length;
                                   if (bytes_read > len)
                                       return false;
                                   return true;
                               }))
    {
        if (body.size() < len)
            return 0;
        memcpy(buffer, body.data(), len);
        return 1;
    }
    else if (body.size() >= len)
    {
        memcpy(buffer, body.data(), len);
        return 1;
    }
    else
    {
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    }
    return 0;
}

bool BaseClient::FileExists(const std::string &path)
{
    uint64_t file_size;
    return Size(path, &file_size);
}

std::vector<DirEntry> BaseClient::ListDir(const std::string &path)
{
    std::vector<DirEntry> out;
    DirEntry entry;
    Util::SetupPreviousFolder(path, &entry);
    out.push_back(entry);

    return out;
}

std::string BaseClient::GetPath(std::string ppath1, std::string ppath2)
{
    std::string path1 = ppath1;
    std::string path2 = ppath2;
    path1 = Util::Trim(Util::Trim(path1, " "), "/");
    path2 = Util::Trim(Util::Trim(path2, " "), "/");
    path1 = this->base_path + ((this->base_path.length() > 0) ? "/" : "") + path1 + "/" + path2;
    if (path1[0] != '/')
        path1 = "/" + path1;
    return path1;
}

std::string BaseClient::GetFullPath(std::string ppath1)
{
    std::string path1 = ppath1;
    path1 = Util::Trim(Util::Trim(path1, " "), "/");
    path1 = this->base_path + "/" + path1;
    Util::ReplaceAll(path1, "//", "/");
    return path1;
}

bool BaseClient::IsConnected()
{
    return this->connected;
}

bool BaseClient::Ping()
{
    if (auto res = client->Head("/"))
    {
        return true;
    }
    else
    {
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    }
    return false;
}

const char *BaseClient::LastResponse()
{
    return this->response;
}

int BaseClient::Quit()
{
    if (client != nullptr)
    {
        delete client;
        client = nullptr;
    }
    return 1;
}

ClientType BaseClient::clientType()
{
    return CLIENT_TYPE_HTTP_SERVER;
}

uint32_t BaseClient::SupportedActions()
{
    return REMOTE_ACTION_DOWNLOAD | REMOTE_ACTION_INSTALL | REMOTE_ACTION_EXTRACT;
}

std::string BaseClient::Escape(const std::string &url)
{
    CURL *curl = curl_easy_init();
    if (curl)
    {
        char *output = curl_easy_escape(curl, url.c_str(), url.length());
        if (output)
        {
            std::string encoded_url = std::string(output);
            curl_free(output);
            return encoded_url;
        }
        curl_easy_cleanup(curl);
    }
    return "";
}

std::string BaseClient::UnEscape(const std::string &url)
{
    CURL *curl = curl_easy_init();
    if (curl)
    {
        int decode_len;
        char *output = curl_easy_unescape(curl, url.c_str(), url.length(), &decode_len);
        if (output)
        {
            std::string decoded_url = std::string(output, decode_len);
            curl_free(output);
            return decoded_url;
        }
        curl_easy_cleanup(curl);
    }
    return "";
}

void *BaseClient::Open(const std::string &path, int flags)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return nullptr;
}

void BaseClient::Close(void *fp)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
}

int BaseClient::GetRange(void *fp, DataSink &sink, uint64_t size, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::GetRange(void *fp, void *buffer, uint64_t size, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::GetRangeStream(const std::string &path, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb)
{
    if (size == 0)
        return 1;

    char range_header[64];
    snprintf(range_header, sizeof(range_header), "bytes=%llu-%llu",
             (unsigned long long)offset, (unsigned long long)(offset + size - 1));
    Headers headers = {{"Range", range_header}};
    SetCookies(headers);

    uint64_t received = 0;
    bool can_serve = true;

    /* One streaming request for the whole range: each received block is
     * forwarded to the callback as it arrives, so a large range is never
     * buffered in memory. Blocking inside the callback throttles the
     * connection instead (backpressure). */
    auto res = client->Get(GetFullPath(path), headers,
                           [&](const httplib::Response &response)
                           {
                               if (response.status == 206)
                               {
                                   /* Make sure the server returned the range we asked for */
                                   std::string content_range = response.get_header_value("Content-Range");
                                   unsigned long long start = 0, end = 0;
                                   if (sscanf(content_range.c_str(), "bytes %llu-%llu", &start, &end) == 2 && start != offset)
                                   {
                                       can_serve = false;
                                       return false;
                                   }
                               }
                               else if (offset != 0)
                               {
                                   /* The server ignored the Range header and sent the file from
                                    * the start, so a non-zero offset cannot be served from it. */
                                   can_serve = false;
                                   return false;
                               }
                               return true;
                           },
                           [&](const char *data, size_t data_length)
                           {
                               if (!can_serve || Activities::Stopped())
                                   return false;

                               /* Clip to the requested range: a server that
                                * overruns it must not push bytes past the end
                                * into the callback. */
                               uint64_t take = MIN((uint64_t)data_length, size - received);
                               if (take == 0)
                                   return false;

                               if (cb(ctx, data, take) != (int)take)
                               {
                                   /* The consumer aborted the transfer. */
                                   can_serve = false;
                                   return false;
                               }
                               received += take;
                               AddTransferredBytes(take);

                               /* Stop as soon as the requested range has been received */
                               return received < size;
                           });

    if (received == size)
        return 1;

    if (!res)
        sprintf(this->response, "%s", httplib::to_string(res.error()).c_str());
    else
        sprintf(this->response, "%s", lang_strings[STR_FAIL_DOWNLOAD_MSG]);

    return 0;
}

void BaseClient::SetClientPathEncoding(bool enabled)
{
    this->client->set_url_encode(enabled);
}
