#include <json-c/json.h>
#include "json_object_ref.h"
#include <fstream>
#include <algorithm>
#include "common.h"
#include "clients/remote_client.h"
#include "clients/github.h"
#include "lang.h"
#include "util.h"
#include "ui_state.h"

using httplib::Client;
using httplib::Headers;
using httplib::Result;

int GithubClient::Connect(const std::string &url, const std::string &username, const std::string &password, bool send_ping)
{
    if (url.find("https://github.com") == std::string::npos)
        return 0;

    this->host_url = "https://api.github.com";
    this->base_path = "/repos" + url.substr(18);
    Util::Rtrim(this->base_path, "/");
    this->base_path += "/releases";
    this->m_download_url = "https://release-assets.githubusercontent.com";

    client = new httplib::Client(this->host_url);
    if (username.length() > 0)
        client->set_basic_auth(username, password);
    client->set_follow_location(false);
    client->set_connection_timeout(10);
    client->set_read_timeout(30);
    client->enable_server_certificate_verification(false);
    client->set_default_headers({{"Referer", "https://github.com"}});
    m_client.Connect(this->m_download_url, "", "");
    m_client.SetClientPathEncoding(false);

    if (!send_ping)
        this->connected = true;
    else if (Ping())
        this->connected = true;

    return 1;
}

std::vector<DirEntry> GithubClient::ListDir(const std::string &path)
{
    std::vector<DirEntry> out;
    DirEntry entry;
    Util::SetupPreviousFolder(path, &entry);
    out.push_back(entry);

    if (!ParseReleases())
        return out;

    if (path.compare("/") == 0) // return releases as folders
    {
        for (std::vector<GitRelease>::iterator release = m_releases.begin(); release != m_releases.end();)
        {
            DirEntry entry;
            entry.isDir = true;
            entry.selectable = true;
            entry.file_size = 0;
            snprintf(entry.directory, 512, "%s", "/");
            snprintf(entry.name, 256, "%s", release->name.c_str());
            snprintf(entry.path, 768, "/%s", release->name.c_str());
            snprintf(entry.display_size, 48, "%s", lang_strings[STR_FOLDER]);
            entry.modified = release->modified;
            
            out.push_back(entry);
            release++;
        }
    }
    else // return assets in the releases matching the path
    {
        std::string tag_name = path.substr(1);
        std::map<std::string, GitAsset> assets = m_assets[tag_name];
        for (std::map<std::string, GitAsset>::iterator asset = assets.begin(); asset != assets.end();)
        {
            DirEntry entry;
            memset(&entry, 0, sizeof(DirEntry));
            entry.isDir = false;
            entry.selectable = true;
            snprintf(entry.directory, 512, "%s", path.c_str());
            snprintf(entry.name, 256, "%s", asset->second.name.c_str());
            snprintf(entry.path, 768, "%s/%s", path.c_str(), asset->second.name.c_str());
            entry.file_size = asset->second.size;
            entry.modified = asset->second.modified;
            DirEntry::SetDisplaySize(&entry);

            out.push_back(entry);
            asset++;
        }
    }

    return out;
}

int GithubClient::Size(const std::string &path, uint64_t *size)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    *size = m_assets[path_parts[0]][path_parts[1]].size;

    return 1;
}

int GithubClient::Head(const std::string &path, void *buffer, uint64_t len)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    return m_client.Head(GetRedirectUrl(path), buffer, len);
}

int GithubClient::Get(const std::string &outputfile, const std::string &path, uint64_t offset)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    std::string url = GetRedirectUrl(path);
    return m_client.Get(outputfile, url, offset);  
}

int GithubClient::Get(SplitFile *split_file, const std::string &path, uint64_t offset)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    return m_client.Get(split_file, GetRedirectUrl(path), offset);  
}

int GithubClient::GetRange(const std::string &path, void *buffer, uint64_t size, uint64_t offset)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    return m_client.GetRange(GetRedirectUrl(path), buffer, size, offset);  
}

int GithubClient::GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset)
{
    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return 0;
    }

    return m_client.GetRange(GetRedirectUrl(path), sink, size, offset);  
}

int GithubClient::GetRangeStream(const std::string &path, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb)
{
    if (size == 0)
        return 1;

    if (!ParseReleases())
        return 0;

    std::vector<std::string> path_parts = Util::Split(path, "/");

    if (path_parts.size() != 2)
    {
        return 0;
    }

    // Release assets live behind their own redirect-resolved URLs, not under
    // the base path, so stream through the asset client like GetRange does.
    return m_client.GetRangeStream(GetRedirectUrl(path), ctx, offset, size, cb);
}

bool GithubClient::ParseReleases()
{
    if (!releases_parsed)
    {
        if (auto res = client->Get(this->base_path + "?per_page=100&page=1"))
        {
            if (HTTP_SUCCESS(res->status))
            {
                json_object *jobj = json_tokener_parse(res->body.c_str());
                JsonObjectRef jobj_ref(jobj);
                struct array_list *areleases = json_object_get_array(jobj);

                for (size_t release_idx = 0; release_idx < areleases->length; ++release_idx)
                {
                    GitRelease release_entry;

                    json_object *release = (json_object *)array_list_get_idx(areleases, release_idx);
                    release_entry.name = JsonGetString(release, "tag_name");
                    std::string date_time = JsonGetString(release, "published_at");

                    auto date_time_array = Util::Split(date_time, "T");
                    auto date_array = Util::Split(date_time_array[0], "-");
                    auto time_array = Util::Split(date_time_array[1], ":");
                    release_entry.modified.year = std::atoi(date_array[0].c_str());
                    release_entry.modified.month = std::atoi(date_array[1].c_str());
                    release_entry.modified.day = std::atoi(date_array[2].c_str());
                    release_entry.modified.hours = std::atoi(time_array[0].c_str());
                    release_entry.modified.minutes = std::atoi(time_array[1].c_str());
                    release_entry.modified.seconds = std::atoi(time_array[2].substr(0,2).c_str());

                    json_object *obj_assets = json_object_object_get(release, "assets");
                    if (json_object_get_type(obj_assets) == json_type_array)
                    {
                        struct array_list *aassets = json_object_get_array(obj_assets);
                        std::map<std::string, GitAsset> assets;

                        for (size_t asset_idx = 0; asset_idx < aassets->length; ++asset_idx)
                        {
                            GitAsset asset_entry;

                            json_object *asset = (json_object *)array_list_get_idx(aassets, asset_idx);
                            asset_entry.name = JsonGetString(asset, "name");
                            asset_entry.size = json_object_get_uint64(json_object_object_get(asset, "size"));
                            std::string date_time = JsonGetString(asset, "updated_at");
                            asset_entry.url = JsonGetString(asset, "browser_download_url");
                            Util::ReplaceAll(asset_entry.url, "https://github.com", "");

                            auto date_time_array = Util::Split(date_time, "T");
                            auto date_array = Util::Split(date_time_array[0], "-");
                            auto time_array = Util::Split(date_time_array[1], ":");
                            asset_entry.modified.year = std::atoi(date_array[0].c_str());
                            asset_entry.modified.month = std::atoi(date_array[1].c_str());
                            asset_entry.modified.day = std::atoi(date_array[2].c_str());
                            asset_entry.modified.hours = std::atoi(time_array[0].c_str());
                            asset_entry.modified.minutes = std::atoi(time_array[1].c_str());
                            asset_entry.modified.seconds = std::atoi(time_array[2].substr(0,2).c_str());

                            assets.insert(std::make_pair(asset_entry.name, asset_entry));
                        }

                        m_assets.insert(std::make_pair(release_entry.name, assets));
                    }

                    m_releases.push_back(release_entry);
                }

                releases_parsed = true;
                return 1;
            }
        }
        return 0;
    }

    return 1;
}

std::string GithubClient::GetRedirectUrl(const std::string &path)
{
    if (!ParseReleases())
        return "";

    std::vector<std::string> path_parts = Util::Split(path, "/");
    
    if (path_parts.size() != 2)
    {
        return "";
    }

    httplib::Client *tmp_client = new httplib::Client("https://github.com");
    tmp_client->set_follow_location(false);
    tmp_client->set_connection_timeout(10);
    tmp_client->set_read_timeout(30);
    tmp_client->enable_server_certificate_verification(false);

    std::string redirect_url = "";
    if (auto res = tmp_client->Get(m_assets[path_parts[0]][path_parts[1]].url))
    {
        if (res->status == 302 || res->status == 301)
        {
            redirect_url = res->get_header_value("Location");
            size_t slash_pos = redirect_url.find('/', 8);
            redirect_url = redirect_url.substr(slash_pos);
        }
    }

    delete(tmp_client);
    return redirect_url;
}

bool GithubClient::SupportsRange(const std::string &path)
{
    // Asset downloads go through BaseClient, which honours Range requests.
    return true;
}
