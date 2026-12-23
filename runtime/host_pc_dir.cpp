/* PC host: makes a folder. C++, because std::filesystem is the same on Windows, Linux and macOS and mkdir() is not. */
#include <filesystem>
#include <system_error>

extern "C" void host_mkdir(const char *path) {
    std::error_code ec;                        /* one that exists is fine; other errors show when a file in it is opened */
    std::filesystem::create_directory(path, ec);
}
