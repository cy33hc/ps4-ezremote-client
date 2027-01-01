#include <regex>
#include <string>
#include <vector>
#include <map>

#include "filehost.h"
#include "1fichier.h"
#include "filehost/alldebrid.h"
#include "filehost/realdebrid.h"
#include "filehost/directhost.h"
#include "filehost/gdrive.h"
#include "filehost/hshop.h"
#include "filehost/mediafire.h"
#include "filehost/pixeldrain.h"
#include "filehost/vimm.h"
#include "config.h"
#include "util.h"

// Host URL patterns are defined in each host's header (e.g. VIMM_REGEX in
// vimm.h) and shared with that host's IsValidUrl.

static std::map<std::string, std::string> cache_downloal_urls;

std::string FileHost::GetUrl()
{
    return url;
}

FileHost *FileHost::getFileHost(const std::string &url, bool use_alldebrid, bool use_realdebrid)
{
    std::regex gdrive_re_1(GDRIVE_REGEX_1);
    std::regex gdrive_re_2(GDRIVE_REGEX_2);
    std::regex hshop_re(HSHOP_REGEX);
    std::regex mediafire_re(MEDIAFIRE_REGEX);
    std::regex pixeldrain_re(PIXELDRAIN_REGEX);
    std::regex fichier_re(FICHIER_REGEX);
    std::regex vimm_re(VIMM_REGEX);

    if (use_alldebrid)
        return new AllDebridHost(url);
    else if (use_realdebrid)
        return new RealDebridHost(url);
    else if (std::regex_match(url, gdrive_re_1) || std::regex_match(url, gdrive_re_2))
        return new GDriveHost(url);
    else if (std::regex_match(url, hshop_re))
        return new HShopHost(url);
    else if (std::regex_match(url, mediafire_re))
        return new MediaFireHost(url);
    else if (std::regex_match(url, pixeldrain_re))
        return new PixelDrainHost(url);
    else if (std::regex_match(url, vimm_re))
        return new VimmHost(url);
    else
        return new DirectHost(url);
}

std::string FileHost::GetCachedDownloadUrl(std::string &hash)
{
    return cache_downloal_urls[hash];
}

void FileHost::AddCacheDownloadUrl(std::string &hash, std::string &url)
{
    std::pair<std::string, std::string> pair = std::make_pair(hash, url);
    cache_downloal_urls.erase(hash);
    cache_downloal_urls.insert(pair);
}
