#ifndef EZ_GDRIVE_HOST_H
#define EZ_GDRIVE_HOST_H

#include "filehost.h"

// Shared with FileHost::getFileHost (filehost.cpp) so the factory and
// GDriveHost::IsValidUrl validate the same URL patterns.
#define GDRIVE_REGEX_1 "https:\\/\\/drive\\.google\\.com\\/file\\/d\\/(.*)\\/(edit|view)\\?usp=(.*)"
#define GDRIVE_REGEX_2 "https:\\/\\/drive\\.google\\.com\\/(.*)uc\\?(id=|export=)(.*)&(id=|export=)(.*)"

class GDriveHost : public FileHost
{
public:
    GDriveHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();
};

#endif