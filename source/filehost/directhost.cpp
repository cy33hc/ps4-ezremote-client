#include <regex>
#include <http/httplib.h>

#include "common.h"
#include "directhost.h"


DirectHost::DirectHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool DirectHost::IsValidUrl()
{
    std::regex regex_1(DIRECTHOST_REGEX);

    if (std::regex_match(url, regex_1))
        return true;
    return false;
}

std::string DirectHost::GetDownloadUrl()
{   
    return url;
}
