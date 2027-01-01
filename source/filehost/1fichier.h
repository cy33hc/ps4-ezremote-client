#ifndef EZ_FICHIER_HOST_H
#define EZ_FICHIER_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) and FichierHost::IsValidUrl.
#define FICHIER_REGEX "https:\\/\\/1fichier\\.com\\/(.*)"

class FichierHost : public FileHost
{
public:
    FichierHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif