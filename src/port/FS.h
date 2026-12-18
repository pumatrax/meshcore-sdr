// Arduino-style file system API (ESP32 / RP2040 flavour) on top of a POSIX directory.
#pragma once
#include "Arduino.h"
#include <dirent.h>
#include <string>

namespace fs {

struct FSInfo {   // as the ESP8266/RP2040 LittleFS API
  size_t totalBytes = 0, usedBytes = 0;
  size_t blockSize = 4096, pageSize = 256, maxOpenFiles = 8, maxPathLength = 256;
};

class File : public Stream {
public:
  File() = default;
  File(FILE* f, std::string name) : f_(f), name_(std::move(name)) {}
  // a directory: full path on disk, for openNextFile()
  File(DIR* d, std::string name, std::string full) : d_(d), name_(std::move(name)), full_(std::move(full)) {}
  File(File&& o) noexcept : f_(o.f_), d_(o.d_), name_(std::move(o.name_)), full_(std::move(o.full_)) {
    o.f_ = nullptr;
    o.d_ = nullptr;
  }
  File& operator=(File&& o) noexcept {
    if (this != &o) {
      close();
      f_ = o.f_; d_ = o.d_; name_ = std::move(o.name_); full_ = std::move(o.full_);
      o.f_ = nullptr; o.d_ = nullptr;
    }
    return *this;
  }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() override { close(); }

  explicit operator bool() const { return f_ != nullptr || d_ != nullptr; }
  bool isDirectory() const { return d_ != nullptr; }
  File openNextFile();   // next entry of a directory (name() is the entry's name), empty File at the end
  size_t write(uint8_t c) override { return f_ && fputc(c, f_) != EOF ? 1 : 0; }
  size_t write(const uint8_t* buf, size_t n) override { return f_ ? fwrite(buf, 1, n, f_) : 0; }
  using Print::write;
  size_t read(uint8_t* buf, size_t n) { return f_ ? fread(buf, 1, n, f_) : 0; }
  int read() override { if (!f_) return -1; int c = fgetc(f_); return c == EOF ? -1 : c; }
  int peek() override { if (!f_) return -1; int c = fgetc(f_); if (c != EOF) ungetc(c, f_); return c == EOF ? -1 : c; }
  int available() override;
  size_t size();
  size_t position() { return f_ ? (size_t)ftell(f_) : 0; }
  bool seek(size_t pos) { return f_ && fseek(f_, (long)pos, SEEK_SET) == 0; }
  void flush() override { if (f_) fflush(f_); }
  void close() {
    if (f_) { fclose(f_); f_ = nullptr; }
    if (d_) { closedir(d_); d_ = nullptr; }
  }
  const char* name() const { return name_.c_str(); }
private:
  FILE* f_ = nullptr;
  DIR* d_ = nullptr;
  std::string name_, full_;
};

class FS {
public:
  explicit FS(std::string root = ".") : root_(std::move(root)) {}
  void setRoot(const std::string& r) { root_ = r; }
  const std::string& root() const { return root_; }
  bool begin();
  File open(const char* path, const char* mode = "r", bool create = false);
  bool exists(const char* path);
  bool remove(const char* path);
  bool mkdir(const char* path);
  bool rmdir(const char* path);
  bool rename(const char* from, const char* to);
  bool format();
  bool info(FSInfo& i);   // size and use of the file system holding the root
  std::string full(const char* path) const;
private:
  std::string root_;
};

}  // namespace fs

using fs::File;
using fs::FS;
using fs::FSInfo;
