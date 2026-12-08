#pragma once

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

// Each worker owns a fresh session directory. Retention may remove closed segments.
class SessionCsv {
  public:
    static constexpr std::size_t segmentBytes = 4 * 1024 * 1024;

    SessionCsv(std::filesystem::path path, std::string header, std::size_t maxBytes)
        : path_(std::move(path)), header_(std::move(header)), maxBytes_(maxBytes) {
        output_.exceptions(std::ios::badbit | std::ios::failbit);
        openSegment();
    }

    void append(const std::string& row, bool flush = false) {
        if (maxBytes_ && header_.size() + row.size() > maxBytes_)
            throw std::length_error("CSV row exceeds segment limit");
        if (maxBytes_ && bytes_ + row.size() > maxBytes_) {
            output_.close();
            for (int i = 2; i >= 1; --i) {
                const auto from = path_.string() + "." + std::to_string(i);
                const auto to = path_.string() + "." + std::to_string(i + 1);
                std::error_code error;
                std::filesystem::rename(from, to, error);
                if (error && error != std::errc::no_such_file_or_directory)
                    throw std::filesystem::filesystem_error("Rotate closed CSV", from, to, error);
            }
            std::filesystem::rename(path_, path_.string() + ".1");
            openSegment();
        }
        output_ << row;
        bytes_ += row.size();
        if (flush)
            output_.flush();
    }

  private:
    void openSegment() {
        output_.open(path_, std::ios::binary | std::ios::trunc);
        output_ << header_;
        output_.flush();
        bytes_ = header_.size();
    }

    std::filesystem::path path_;
    std::string header_;
    std::size_t maxBytes_;
    std::size_t bytes_ = 0;
    std::ofstream output_;
};
