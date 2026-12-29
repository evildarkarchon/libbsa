#pragma once

/// Shared RAII Win32 file-handle guard for opening/sharing unit tests.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <filesystem>

namespace libbsa::tests {

/// Owns a real native handle so assertion failures cannot leave a sharing conflict behind.
class scoped_native_file_handle final {
   public:
    /// Opens the existing fixture with the access and sharing contract under test.
    scoped_native_file_handle(const std::filesystem::path& path, DWORD access, DWORD sharing)
        : handle_{::CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr)} {}

    /// Releases any successfully opened native handle.
    ~scoped_native_file_handle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }

    scoped_native_file_handle(const scoped_native_file_handle&) = delete;
    scoped_native_file_handle& operator=(const scoped_native_file_handle&) = delete;

    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

   private:
    HANDLE handle_;
};

}  // namespace libbsa::tests
