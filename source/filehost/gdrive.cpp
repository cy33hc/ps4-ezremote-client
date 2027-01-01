#include <regex>

#include "common.h"
#include "config.h"
#include "gdrive.h"

GDriveHost::GDriveHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool GDriveHost::IsValidUrl()
{
    std::regex regex_1(GDRIVE_REGEX_1);
    std::regex regex_2(GDRIVE_REGEX_2);

    if (std::regex_match(url, regex_1) || std::regex_match(url, regex_2))
        return true;
    return false;
}

std::string GDriveHost::GetDownloadUrl()
{
    // The share page no longer carries a download-form (Google moved to a
    // JS-driven viewer), and large files sit behind a "Download warning"
    // confirmation page. Pull the file id out of the URL and build the direct
    // usercontent URL instead: confirm=t skips the warning page and serves the
    // file as application/octet-stream, Range included, so the size probe and
    // the parallel/resumable downloads all work against it.
    std::smatch match;
    std::string file_id;

    std::regex file_re("https://drive\\.google\\.com/file/d/([^/?#]+)");
    std::regex uc_re("https://drive\\.google\\.com/.*[?&]id=([^&]+)");

    if (std::regex_search(url, match, file_re))
        file_id = match[1];
    else if (std::regex_search(url, match, uc_re))
        file_id = match[1];

    if (file_id.empty())
        return "";

    return "https://drive.usercontent.google.com/download?id=" + file_id + "&export=download&confirm=t";
}