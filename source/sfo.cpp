#include <cstring>
#include "sfo.h"

static constexpr uint32_t SFO_MAGIC = 0x46535000;

namespace SFO {
    const char* GetString(const char* buffer, size_t size, const char *name)
    {
        if (buffer == nullptr || name == nullptr || size < sizeof(SfoHeader))
            return nullptr;

        const SfoHeader* header = reinterpret_cast<const SfoHeader*>(buffer);
        const SfoEntry* entries =
                reinterpret_cast<const SfoEntry*>(buffer + sizeof(SfoHeader));

        if (header->magic != SFO_MAGIC)
            return nullptr;

        if (header->count > (size - sizeof(SfoHeader)) / sizeof(SfoEntry))
            return nullptr;

        if (header->keyofs > size || header->valofs > size)
            return nullptr;

        for (uint32_t i = 0; i < header->count; i++) {
            if (entries[i].nameofs >= size - header->keyofs)
                continue;

            size_t key_offset = static_cast<size_t>(header->keyofs) + entries[i].nameofs;
            const char* key = buffer + key_offset;
            if (memchr(key, '\0', size - key_offset) == nullptr)
                continue;

            if (strcmp(key, name) == 0)
            {
                if (entries[i].dataofs >= size - header->valofs)
                    return nullptr;

                size_t val_offset = static_cast<size_t>(header->valofs) + entries[i].dataofs;
                const char* value = buffer + val_offset;
                if (memchr(value, '\0', size - val_offset) == nullptr)
                    return nullptr;

                return value;
            }
        }
        
        return nullptr;
    }

    std::map<std::string, std::string> GetParams(const char* buffer, size_t size)
    {
        std::map<std::string, std::string> out;

        if (buffer == nullptr || size < sizeof(SfoHeader))
            return out;

        const SfoHeader* header = reinterpret_cast<const SfoHeader*>(buffer);
        const SfoEntry* entries =
                reinterpret_cast<const SfoEntry*>(buffer + sizeof(SfoHeader));

        if (header->magic != SFO_MAGIC)
            return out;

        if (header->count > (size - sizeof(SfoHeader)) / sizeof(SfoEntry))
            return out;

        if (header->keyofs > size || header->valofs > size)
            return out;

        for (uint32_t i = 0; i < header->count; i++) {
            if (entries[i].nameofs >= size - header->keyofs)
                continue;

            size_t key_offset = static_cast<size_t>(header->keyofs) + entries[i].nameofs;
            const char* key = buffer + key_offset;
            if (memchr(key, '\0', size - key_offset) == nullptr)
                continue;

            if (entries[i].dataofs >= size - header->valofs)
                continue;

            size_t val_offset = static_cast<size_t>(header->valofs) + entries[i].dataofs;
            if (entries[i].type == 2)
            {
                const char* value = buffer + val_offset;
                if (memchr(value, '\0', size - val_offset) == nullptr)
                    continue;
                out.insert(std::make_pair(key, value));
            }
            else
            {
                if (size - val_offset < sizeof(uint32_t))
                    continue;
                uint32_t value = 0;
                memcpy(&value, buffer + val_offset, sizeof(value));
                out.insert(std::make_pair(key, std::to_string(value)));
            }
        }

        return out;
    }
}