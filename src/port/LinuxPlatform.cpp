// Linux implementations of the Arduino shim: time, RNG, console serial, file system.
#include "Arduino.h"
#include "FS.h"
#include "LittleFS.h"

#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>

static const auto t_boot = std::chrono::steady_clock::now();

unsigned long millis() {
  return (unsigned long)std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - t_boot).count();
}
unsigned long micros() {
  return (unsigned long)std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now() - t_boot).count();
}
void delay(unsigned long ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void delayMicroseconds(unsigned int us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }

static std::mt19937& rng() {
  static std::mt19937 g(std::random_device{}());
  return g;
}
long random(long max) { return max <= 0 ? 0 : (long)(rng()() % (unsigned long)max); }
long random(long min, long max) { return max <= min ? min : min + random(max - min); }
void randomSeed(unsigned long seed) { rng().seed((uint32_t)seed); }

// ------------------------------------------------------------------ console serial
LinuxSerial Serial;

size_t LinuxSerial::write(uint8_t c) { return fputc(c, stdout) == EOF ? 0 : 1; }
size_t LinuxSerial::write(const uint8_t* buf, size_t n) { return fwrite(buf, 1, n, stdout); }

static bool stdinNonBlocking() {
  static bool done = false, ok = false;
  if (!done) {
    done = true;
    int fl = fcntl(0, F_GETFL);
    ok = fl >= 0 && fcntl(0, F_SETFL, fl | O_NONBLOCK) == 0;
  }
  return ok;
}
int LinuxSerial::peek() {
  if (peeked_ >= 0) return peeked_;
  if (!stdinNonBlocking()) return -1;
  unsigned char c;
  ssize_t r = ::read(0, &c, 1);
  if (r == 1) { peeked_ = c; return c; }
  return -1;
}
int LinuxSerial::available() { return peek() >= 0 ? 1 : 0; }
int LinuxSerial::read() {
  int c = peek();
  peeked_ = -1;
  return c;
}

// ------------------------------------------------------------------ file system
namespace fs {

int File::available() {
  if (!f_) return 0;
  long cur = ftell(f_);
  fseek(f_, 0, SEEK_END);
  long end = ftell(f_);
  fseek(f_, cur, SEEK_SET);
  return (int)(end - cur);
}

size_t File::size() {
  if (!f_) return 0;
  struct stat st;
  fflush(f_);
  return fstat(fileno(f_), &st) == 0 ? (size_t)st.st_size : 0;
}

std::string FS::full(const char* path) const {
  std::string p = path ? path : "";
  if (p.empty() || p[0] != '/') p = "/" + p;
  return root_ + p;
}

static void mkdirs(const std::string& dir) {
  std::string cur;
  for (size_t i = 0; i < dir.size(); i++) {
    cur += dir[i];
    if ((dir[i] == '/' && i > 0) || i + 1 == dir.size()) ::mkdir(cur.c_str(), 0755);
  }
}

bool FS::begin() { mkdirs(root_); return true; }

File FS::open(const char* path, const char* mode, bool create) {
  std::string p = full(path);
  const char* m = "rb";
  if (mode && mode[0] == 'w') m = "wb";
  else if (mode && mode[0] == 'a') m = "ab";
  else if (mode && mode[0] == 'r' && mode[1] == '+') m = "r+b";
  if ((m[0] == 'w' || m[0] == 'a') || create) {
    size_t slash = p.rfind('/');
    if (slash != std::string::npos) mkdirs(p.substr(0, slash));
  }
  if (m[0] == 'r') {
    struct stat st;
    if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {   // a directory: listed with openNextFile()
      DIR* d = opendir(p.c_str());
      return d ? File(d, path ? path : "", p) : File();
    }
  }
  FILE* f = fopen(p.c_str(), m);
  return File(f, path ? path : "");
}

File File::openNextFile() {
  if (!d_) return File();
  while (dirent* e = readdir(d_)) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    std::string p = full_ + "/" + e->d_name;
    struct stat st;
    if (stat(p.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      DIR* d = opendir(p.c_str());
      if (d) return File(d, e->d_name, p);
      continue;
    }
    FILE* f = fopen(p.c_str(), "rb");
    if (f) return File(f, e->d_name);
  }
  return File();
}

bool FS::info(FSInfo& i) {
  struct statvfs v;
  if (statvfs(root_.c_str(), &v) != 0) return false;
  i.blockSize = v.f_frsize;
  i.totalBytes = (size_t)v.f_blocks * v.f_frsize;
  i.usedBytes = (size_t)(v.f_blocks - v.f_bfree) * v.f_frsize;
  return true;
}

bool FS::exists(const char* path) { struct stat st; return stat(full(path).c_str(), &st) == 0; }
bool FS::remove(const char* path) { return ::unlink(full(path).c_str()) == 0; }
bool FS::mkdir(const char* path) { mkdirs(full(path)); return true; }
bool FS::rmdir(const char* path) { return ::rmdir(full(path).c_str()) == 0; }
bool FS::rename(const char* a, const char* b) { return ::rename(full(a).c_str(), full(b).c_str()) == 0; }

static void rmTree(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  while (dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    std::string p = dir + "/" + n;
    struct stat st;
    if (lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) { rmTree(p); ::rmdir(p.c_str()); }
    else ::unlink(p.c_str());
  }
  closedir(d);
}

bool FS::format() { rmTree(root_); mkdirs(root_); return true; }

}  // namespace fs

fs::FS LittleFS("./meshcore-data");
