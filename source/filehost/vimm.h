#ifndef EZ_VIMM_HOST_H
#define EZ_VIMM_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) so the factory and
// VimmHost::IsValidUrl validate the same URL pattern.
#define VIMM_REGEX "https:\\/\\/vimm\\.net\\/vault\\/(.*)"

class VimmHost : public FileHost
{
public:
    VimmHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif
