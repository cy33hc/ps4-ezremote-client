#ifndef EZ_FILEHOST_H
#define EZ_FILEHOST_H

#include <string>
#include <vector>

class FileHost
{
public:
    FileHost(const std::string &url) { this->url = url; };
    virtual ~FileHost(){};
    virtual bool IsValidUrl() = 0;
    virtual std::string GetDownloadUrl() = 0;
    std::string GetUrl();

    virtual void SetReferer(const std::string &referer) { this->referer = referer; }
    virtual std::string GetReferer() { return this->referer; }

    static FileHost *getFileHost(const std::string &url, bool use_alldebrid = false, bool use_realdebrid = false);
    static std::string GetCachedDownloadUrl(std::string &hash);
    static void AddCacheDownloadUrl(std::string &hash, std::string &url);

protected:
    // The scheme://host[:port] origin of a URL, or "" when it has no scheme.
    static std::string UrlOrigin(const std::string &url)
    {
        size_t scheme_pos = url.find("://");
        if (scheme_pos == std::string::npos)
            return "";
        size_t end_pos = url.find_first_of("/?", scheme_pos + 3);
        if (end_pos == std::string::npos)
            end_pos = url.length();
        return url.substr(0, end_pos);
    }

    std::string url;
    std::string referer;
};

#endif