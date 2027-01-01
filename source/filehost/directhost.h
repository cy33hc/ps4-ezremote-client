#ifndef EZ_DIRECT_HOST_H
#define EZ_DIRECT_HOST_H

#include "filehost.h"

// URL pattern accepted by DirectHost::IsValidUrl. DirectHost is the factory
// fallback, so getFileHost does not match on it.
#define DIRECTHOST_REGEX "https?://[^/?#\\s]+/[^\\s]*"

class DirectHost : public FileHost
{
public:
    DirectHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif