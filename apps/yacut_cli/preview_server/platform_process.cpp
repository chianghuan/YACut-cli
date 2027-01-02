// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/platform_process.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace yacut::preview_server {

namespace {

namespace fs = std::filesystem;

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view s) {
  if (s.empty()) {
    return {};
  }
  const int needed =
      ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
  return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
  if (ws.empty()) {
    return {};
  }
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                           nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed,
                        nullptr, nullptr);
  return out;
}

std::wstring get_win_env(const wchar_t* name) {
  const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) {
    return {};
  }
  std::wstring out(needed, L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, out.data(), needed);
  if (written == 0 || written >= needed) {
    return {};
  }
  out.resize(written);
  return out;
}

std::wstring quote_win_arg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(arg);
  }
  std::wstring out;
  out.push_back(L'"');
  for (auto it = arg.begin();; ++it) {
    std::size_t backslashes = 0;
    while (it != arg.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == arg.end()) {
      out.append(backslashes * 2U, L'\\');
      break;
    }
    if (*it == L'"') {
      out.append(backslashes * 2U + 1U, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(*it);
    }
  }
  out.push_back(L'"');
  return out;
}
#endif

}  // namespace

fs::path get_home_dir() {
#if defined(_WIN32)
  if (const std::wstring up = get_win_env(L"USERPROFILE"); !up.empty()) {
    return fs::path(up);
  }
  if (const std::wstring home = get_win_env(L"HOME"); !home.empty()) {
    return fs::path(home);
  }
#else
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return fs::path(home);
  }
#endif
  return fs::temp_directory_path();
}

fs::path get_self_exe_path() {
#if defined(_WIN32)
  std::wstring buf(32768, L'\0');
  const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (len == 0 || len >= buf.size()) {
    return {};
  }
  buf.resize(len);
  return fs::path(buf);
#elif defined(__APPLE__)
  std::uint32_t size = 0;
  ::_NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (::_NSGetExecutablePath(buf.data(), &size) == 0) {
    return fs::weakly_canonical(fs::path(buf.c_str()));
  }
  return {};
#else
  std::error_code ec;
  return fs::read_symlink("/proc/self/exe", ec);
#endif
}

std::string get_env_utf8(const char* name) {
#if defined(_WIN32)
  const std::wstring wname = utf8_to_wide(name);
  if (const std::wstring val = get_win_env(wname.c_str()); !val.empty()) {
    return wide_to_utf8(val);
  }
#else
  if (const char* val = std::getenv(name); val != nullptr && val[0] != '\0') {
    return std::string(val);
  }
#endif
  return {};
}

fs::path path_from_utf8(std::string_view utf8) {
#if defined(_WIN32)
  return fs::path(utf8_to_wide(utf8));
#else
  return fs::path(std::string(utf8));
#endif
}

std::string path_to_utf8(const fs::path& path) {
#if defined(_WIN32)
  return wide_to_utf8(path.wstring());
#else
  return path.string();
#endif
}

bool spawn_detached_and_read_line(const fs::path& exe, const std::vector<std::string>& args,
                                  int timeout_ms, std::string& line_out, std::string& err_out) {
  line_out.clear();
  if (exe.empty()) {
    err_out = "Empty executable path";
    return false;
  }

#if defined(_WIN32)
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE h_read = nullptr;
  HANDLE h_write = nullptr;
  if (!::CreatePipe(&h_read, &h_write, &sa, 0)) {
    err_out = "CreatePipe failed";
    return false;
  }
  ::SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

  HANDLE h_nul = ::CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);

  std::wstring cmdline = quote_win_arg(exe.wstring());
  for (const std::string& a : args) {
    cmdline.push_back(L' ');
    cmdline += quote_win_arg(utf8_to_wide(a));
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : nullptr;
  si.hStdOutput = h_write;
  si.hStdError = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : nullptr;

  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | DETACHED_PROCESS;
  const BOOL ok = ::CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE, flags,
                                   nullptr, nullptr, &si, &pi);

  ::CloseHandle(h_write);
  if (h_nul != INVALID_HANDLE_VALUE) {
    ::CloseHandle(h_nul);
  }
  if (!ok) {
    ::CloseHandle(h_read);
    err_out = "CreateProcessW failed (error " + std::to_string(::GetLastError()) + ")";
    return false;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  std::string buf;
  while (std::chrono::steady_clock::now() < deadline) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(h_read, nullptr, 0, nullptr, &avail, nullptr)) {
      break;
    }
    if (avail > 0) {
      std::array<char, 512> chunk{};
      DWORD got = 0;
      const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
      if (!::ReadFile(h_read, chunk.data(), to_read, &got, nullptr) || got == 0) {
        break;
      }
      buf.append(chunk.data(), got);
      const std::size_t nl = buf.find('\n');
      if (nl != std::string::npos) {
        line_out = buf.substr(0, nl);
        if (!line_out.empty() && line_out.back() == '\r') {
          line_out.pop_back();
        }
        break;
      }
    } else {
      DWORD exit_code = 0;
      if (::GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code != STILL_ACTIVE) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

  ::CloseHandle(h_read);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);
#else
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) {
    err_out = "pipe() failed";
    return false;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    err_out = "fork() failed";
    return false;
  }
  if (pid == 0) {
    ::setsid();
    ::close(pipefd[0]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1U);
    argv_storage.push_back(exe.string());
    for (const std::string& a : args) {
      argv_storage.push_back(a);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1U);
    for (std::string& a : argv_storage) {
      argv_ptrs.push_back(a.data());
    }
    argv_ptrs.push_back(nullptr);
    ::execv(exe.c_str(), argv_ptrs.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  std::string buf;
  while (std::chrono::steady_clock::now() < deadline) {
    pollfd pfd{};
    pfd.fd = pipefd[0];
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 100);
    if (pr > 0) {
      std::array<char, 512> chunk{};
      const ssize_t got = ::read(pipefd[0], chunk.data(), chunk.size());
      if (got <= 0) {
        break;
      }
      buf.append(chunk.data(), static_cast<std::size_t>(got));
      const std::size_t nl = buf.find('\n');
      if (nl != std::string::npos) {
        line_out = buf.substr(0, nl);
        break;
      }
    } else if (pr < 0) {
      break;
    }
  }
  ::close(pipefd[0]);
#endif

  if (line_out.empty()) {
    err_out = "Timed out waiting for child handshake line";
    return false;
  }
  return true;
}

bool open_url_in_browser(const std::string& url) {
  if (url.empty()) {
    return false;
  }
#if defined(_WIN32)
  const std::wstring wurl = utf8_to_wide(url);
  const auto res = reinterpret_cast<std::intptr_t>(
      ::ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  return res > 32;
#else
  const pid_t pid = ::fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    ::setsid();
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
#if defined(__APPLE__)
    const char* cmd = "open";
#else
    const char* cmd = "xdg-open";
#endif
    ::execlp(cmd, cmd, url.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  return true;
#endif
}

std::optional<std::string> show_save_file_dialog(const std::string& default_path,
                                                 const std::string& default_ext) {
#if defined(_WIN32)
  const std::string ext = default_ext.empty() ? "mp4" : default_ext;
  std::wstring wext = utf8_to_wide(ext);
  std::wstring filter;
  filter.append(wext).append(L" (*.").append(wext).append(L")");
  filter.push_back(L'\0');
  filter.append(L"*.").append(wext);
  filter.push_back(L'\0');
  filter.append(L"All Files (*.*)");
  filter.push_back(L'\0');
  filter.append(L"*.*");
  filter.push_back(L'\0');
  filter.push_back(L'\0');

  std::array<wchar_t, 4096> file_buf{};
  std::wstring initial_dir;
  if (!default_path.empty()) {
    const fs::path p = path_from_utf8(default_path);
    if (p.has_parent_path()) {
      initial_dir = p.parent_path().wstring();
    }
    const std::wstring fname = p.filename().wstring();
    const std::size_t n = std::min(fname.size(), file_buf.size() - 1U);
    std::copy_n(fname.data(), n, file_buf.data());
    file_buf[n] = L'\0';
  }

  // Create a hidden topmost owner window so the Save File dialog always appears above the
  // foreground host app (e.g. Antigravity / browser) even when invoked from a background daemon.
  HWND owner = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0,
                                 0, 0, nullptr, nullptr, nullptr, nullptr);
  if (owner != nullptr) {
    ::SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = owner;
  ofn.lpstrFilter = filter.c_str();
  ofn.lpstrFile = file_buf.data();
  ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
  ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
  ofn.lpstrDefExt = wext.c_str();
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
  const BOOL ok = ::GetSaveFileNameW(&ofn);
  if (owner != nullptr) {
    ::DestroyWindow(owner);
  }
  if (ok != 0) {
    return wide_to_utf8(file_buf.data());
  }
  return std::nullopt;
#else
  (void)default_path;
  (void)default_ext;
  return std::nullopt;
#endif
}

std::optional<std::string> show_open_file_dialog(const std::string& initial_path) {
#if defined(_WIN32)
  std::wstring filter;
  filter.append(L"YACut Drafts & Media (*.json;*.mp4;*.mov;*.mkv;*.webm;*.mp3;*.wav;*.m4a)");
  filter.push_back(L'\0');
  filter.append(L"*.json;*.mp4;*.mov;*.mkv;*.webm;*.mp3;*.wav;*.m4a");
  filter.push_back(L'\0');
  filter.append(L"YACut Draft (*.json)");
  filter.push_back(L'\0');
  filter.append(L"*.json");
  filter.push_back(L'\0');
  filter.append(L"All Files (*.*)");
  filter.push_back(L'\0');
  filter.append(L"*.*");
  filter.push_back(L'\0');
  filter.push_back(L'\0');

  std::array<wchar_t, 4096> file_buf{};
  std::wstring initial_dir;
  if (!initial_path.empty()) {
    const fs::path p = path_from_utf8(initial_path);
    std::error_code ec;
    if (fs::is_directory(p, ec)) {
      initial_dir = p.wstring();
    } else if (p.has_parent_path()) {
      initial_dir = p.parent_path().wstring();
    }
  }

  HWND owner = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0,
                                 0, 0, nullptr, nullptr, nullptr, nullptr);
  if (owner != nullptr) {
    ::SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = owner;
  ofn.lpstrFilter = filter.c_str();
  ofn.lpstrFile = file_buf.data();
  ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
  ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  const BOOL ok = ::GetOpenFileNameW(&ofn);
  if (owner != nullptr) {
    ::DestroyWindow(owner);
  }
  if (ok != 0) {
    return wide_to_utf8(file_buf.data());
  }
  return std::nullopt;
#else
  (void)initial_path;
  return std::nullopt;
#endif
}

std::optional<std::string> show_open_folder_dialog(const std::string& initial_dir) {
#if defined(_WIN32)
  const HRESULT hr_init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool need_uninit = SUCCEEDED(hr_init);

  std::optional<std::string> result;
  IFileOpenDialog* dlg = nullptr;
  if (SUCCEEDED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) &&
      dlg != nullptr) {
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
      dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    if (!initial_dir.empty()) {
      const fs::path p = path_from_utf8(initial_dir);
      std::error_code ec;
      const fs::path dir = fs::is_directory(p, ec) ? p : p.parent_path();
      if (!dir.empty()) {
        IShellItem* init_item = nullptr;
        if (SUCCEEDED(::SHCreateItemFromParsingName(dir.wstring().c_str(), nullptr,
                                                    IID_PPV_ARGS(&init_item))) &&
            init_item != nullptr) {
          dlg->SetFolder(init_item);
          init_item->Release();
        }
      }
    }

    HWND owner = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0,
                                   0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    if (owner != nullptr) {
      ::SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (SUCCEEDED(dlg->Show(owner))) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dlg->GetResult(&item)) && item != nullptr) {
        PWSTR psz_path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) && psz_path != nullptr) {
          result = wide_to_utf8(psz_path);
          ::CoTaskMemFree(psz_path);
        }
        item->Release();
      }
    }
    if (owner != nullptr) {
      ::DestroyWindow(owner);
    }
    dlg->Release();
  }

  if (need_uninit) {
    ::CoUninitialize();
  }
  return result;
#else
  (void)initial_dir;
  return std::nullopt;
#endif
}

std::vector<std::string> show_open_media_files_dialog(const std::string& initial_dir) {
  std::vector<std::string> results;
#if defined(_WIN32)
  const HRESULT hr_init =
      ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool need_uninit = SUCCEEDED(hr_init);

  IFileOpenDialog* dlg = nullptr;
  if (SUCCEEDED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) &&
      dlg != nullptr) {
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
      dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST |
                      FOS_PATHMUSTEXIST);
    }
    const COMDLG_FILTERSPEC filters[] = {
        {L"Media Files (Video / Audio / Image)",
         L"*.mp4;*.mov;*.mkv;*.webm;*.avi;*.m4v;*.mp3;*.wav;*.m4a;*.flac;*.aac;*.ogg;*.png;*.jpg;*.jpeg;*.webp"},
        {L"Video Files", L"*.mp4;*.mov;*.mkv;*.webm;*.avi;*.m4v"},
        {L"Audio Files", L"*.mp3;*.wav;*.m4a;*.flac;*.aac;*.ogg"},
        {L"Image Files", L"*.png;*.jpg;*.jpeg;*.webp"},
        {L"All Files (*.*)", L"*.*"},
    };
    dlg->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
    dlg->SetFileTypeIndex(1);

    if (!initial_dir.empty()) {
      const fs::path p = path_from_utf8(initial_dir);
      std::error_code ec;
      const fs::path dir = fs::is_directory(p, ec) ? p : p.parent_path();
      if (!dir.empty()) {
        IShellItem* init_item = nullptr;
        if (SUCCEEDED(::SHCreateItemFromParsingName(dir.wstring().c_str(), nullptr,
                                                    IID_PPV_ARGS(&init_item))) &&
            init_item != nullptr) {
          dlg->SetFolder(init_item);
          init_item->Release();
        }
      }
    }

    HWND owner = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0,
                                   0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    if (owner != nullptr) {
      ::SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (SUCCEEDED(dlg->Show(owner))) {
      IShellItemArray* items = nullptr;
      if (SUCCEEDED(dlg->GetResults(&items)) && items != nullptr) {
        DWORD count = 0;
        if (SUCCEEDED(items->GetCount(&count))) {
          for (DWORD i = 0; i < count; ++i) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(items->GetItemAt(i, &item)) && item != nullptr) {
              PWSTR psz_path = nullptr;
              if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) &&
                  psz_path != nullptr) {
                results.push_back(wide_to_utf8(psz_path));
                ::CoTaskMemFree(psz_path);
              }
              item->Release();
            }
          }
        }
        items->Release();
      }
    }
    if (owner != nullptr) {
      ::DestroyWindow(owner);
    }
    dlg->Release();
  }

  if (need_uninit) {
    ::CoUninitialize();
  }
#else
  (void)initial_dir;
#endif
  return results;
}

}  // namespace yacut::preview_server
