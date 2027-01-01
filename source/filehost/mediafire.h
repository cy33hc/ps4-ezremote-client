#ifndef EZ_MEDIAFIRE_HOST_H
#define EZ_MEDIAFIRE_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) so the factory and
// MediaFireHost::IsValidUrl validate the same URL pattern.
#define MEDIAFIRE_REGEX "https:\\/\\/www\\.mediafire\\.com\\/file\\/(.*)\\/(.*)\\/file"

class MediaFireHost : public FileHost
{
public:
    MediaFireHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif