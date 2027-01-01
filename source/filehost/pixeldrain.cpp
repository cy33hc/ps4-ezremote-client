#include <regex>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include <http/httplib.h>

#include "common.h"
#include "pixeldrain.h"


PixelDrainHost::PixelDrainHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool PixelDrainHost::IsValidUrl()
{
    std::regex re(PIXELDRAIN_REGEX);

    if (std::regex_match(url, re))
        return true;
    return false;
}

std::string PixelDrainHost::GetDownloadUrl()
{
    std::regex re(PIXELDRAIN_REGEX);
    std::smatch matches;

    if(std::regex_search(url, matches, re))
    {
        if (matches.size() > 1)
        {
            return std::string("https://pixeldrain.com/api/file/") + matches[1].str() + "?download=";
        }
    }
    return "";
}
