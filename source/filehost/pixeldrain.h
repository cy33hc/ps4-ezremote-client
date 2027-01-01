#ifndef EZ_PIXELDRAIN_HOST_H
#define EZ_PIXELDRAIN_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) so the factory and
// PixelDrainHost::IsValidUrl validate the same URL pattern.
#define PIXELDRAIN_REGEX "https:\\/\\/pixeldrain\\.com\\/u\\/(.*)"

class PixelDrainHost : public FileHost
{
public:
    PixelDrainHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif