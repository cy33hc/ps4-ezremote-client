#ifndef EZ_HSHOP_HOST_H
#define EZ_HSHOP_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) so the factory and
// HShopHost::IsValidUrl validate the same URL pattern.
#define HSHOP_REGEX "https:\\/\\/hshop\\.erista\\.me\\/t\\/(.*)"

class HShopHost : public FileHost
{
public:
    HShopHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif
