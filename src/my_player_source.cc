#include "my_player.h"
#include <cstdio>
#include <utility>

FilePlayerSource::FilePlayerSource(std::string path) 
    : path_(std::move(path)) 
{}

FilePlayerSource::~FilePlayerSource() { Close(); }

esp_err_t FilePlayerSource::Open()
{
    Close();
    if (path_.empty()) return ESP_ERR_INVALID_ARG;

    file_ = std::fopen(path_.c_str(), "rb");

    return file_ == nullptr ? ESP_ERR_NOT_FOUND : ESP_OK;
}


PlayerSourceStatus FilePlayerSource::Read(uint8_t* buf, size_t capacity, size_t& out_read)
{
    if (file_ == nullptr)   return PlayerSourceStatus::kError;
    if (capacity == 0)      return PlayerSourceStatus::kNoData;

    out_read = 0;
    const size_t n = std::fread(buf, 1, capacity, file_);
    if (n > 0) {
        out_read = n;
        return PlayerSourceStatus::kData;
    }
    if (std::ferror(file_)) return PlayerSourceStatus::kError;

    return PlayerSourceStatus::kEof;
}

void FilePlayerSource::Close()
{
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}
