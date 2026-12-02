// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "client/ollama_client.h"

#include "common/utf8_text.h"

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace spot_checker {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

constexpr int kHttpVersion11 = 11;
constexpr int kMinTimeoutSec = 1;
constexpr int kConnectTimeoutSec = 10;
constexpr int kTagsQueryTimeoutSec = 10;
constexpr int kReadinessProbeTimeoutSec = 2;
constexpr int kUnloadTimeoutSec = 3;
constexpr DWORD kZeroWaitMs = 0;
constexpr DWORD kEarlyAbortWaitMs = 500;
constexpr DWORD kJobRundownPollMs = 10;
constexpr DWORD kShutdownWaitMs = 3000;
constexpr DWORD kResumeThreadFailure = static_cast<DWORD>(-1);
constexpr UINT kTerminateFallbackExitCode = 1;
constexpr std::size_t kMaxManagedSpawnAttempts = 3;
constexpr std::size_t kHostPortOverheadBytes = 10;
constexpr std::uint64_t kBytesPerKib = 1024ULL;
constexpr std::uint64_t kBytesPerMib = kBytesPerKib * kBytesPerKib;
constexpr std::uint64_t kMaxResponseBodyBytes = 64ULL * kBytesPerMib;

constexpr std::string_view kLoopbackIp = "127.0.0.1";
constexpr std::string_view kOllamaTagsTarget = "/api/tags";
constexpr std::string_view kOllamaChatTarget = "/api/chat";
constexpr std::string_view kUserAgentHeader = "vn-spot-checker-ollama/1.0";
constexpr std::string_view kJsonContentType = "application/json";

constexpr std::string_view kEnvKeyOllamaHostLower = "ollama_host";
constexpr std::string_view kEnvKeyOllamaModelsLower = "ollama_models";
constexpr std::string_view kEnvKeyOllamaKvCacheTypeLower =
    "ollama_kv_cache_type";
constexpr std::wstring_view kOllamaHostEnvPrefix = L"OLLAMA_HOST=127.0.0.1:";
constexpr std::wstring_view kOllamaModelsEnvPrefix = L"OLLAMA_MODELS=";

static std::string_view strip_ipv6_brackets(std::string_view host) noexcept {
    if (host.size() >= 2U && host.front() == '[' && host.back() == ']') {
        return host.substr(1U, host.size() - 2U);
    }
    return host;
}

static std::string format_host_header(std::string_view host,
                                      std::uint16_t port) {
    const std::string_view clean_host = strip_ipv6_brackets(host);
    const bool is_ipv6 = clean_host.find(':') != std::string_view::npos;
    std::string out;
    out.reserve(clean_host.size() + kHostPortOverheadBytes);
    if (is_ipv6) {
        out.push_back('[');
        out.append(clean_host);
        out.push_back(']');
    } else {
        out.append(clean_host);
    }
    out.push_back(':');
    out.append(std::to_string(port));
    return out;
}

static std::string format_http_base_url(std::string_view host,
                                        std::uint16_t port) {
    return "http://" + format_host_header(host, port);
}

static std::string format_win32_error(DWORD error_code) {
    wchar_t* msg_buf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                        FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = ::FormatMessageW(
        flags, nullptr, error_code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    if (len == 0 || msg_buf == nullptr) {
        return "Win32 error " + std::to_string(error_code);
    }
    std::string utf8 = wide_to_utf8(std::wstring_view(msg_buf, len));
    ::LocalFree(msg_buf);
    return trim_ascii(utf8) + " (Win32 error " + std::to_string(error_code) +
           ")";
}

class UniqueWinHandle {
public:
    UniqueWinHandle() noexcept = default;
    explicit UniqueWinHandle(HANDLE h) noexcept
        : handle_(is_valid_raw(h) ? h : nullptr) {}

    ~UniqueWinHandle() { reset(); }

    UniqueWinHandle(const UniqueWinHandle&) = delete;
    UniqueWinHandle& operator=(const UniqueWinHandle&) = delete;

    UniqueWinHandle(UniqueWinHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueWinHandle& operator=(UniqueWinHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void reset(HANDLE next = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::CloseHandle(handle_);
            handle_ = nullptr;
        }
        if (is_valid_raw(next)) {
            handle_ = next;
        }
    }

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr; }

private:
    static bool is_valid_raw(HANDLE h) noexcept {
        return h != nullptr && h != INVALID_HANDLE_VALUE;
    }

    HANDLE handle_ = nullptr;
};

struct EnvStringsGuard {
    explicit EnvStringsGuard(wchar_t* block) noexcept : raw(block) {}
    ~EnvStringsGuard() {
        if (raw != nullptr) {
            ::FreeEnvironmentStringsW(raw);
        }
    }

    EnvStringsGuard(const EnvStringsGuard&) = delete;
    EnvStringsGuard& operator=(const EnvStringsGuard&) = delete;

    wchar_t* raw = nullptr;
};

static std::vector<wchar_t> build_child_environment_block(
    std::uint16_t port,
    const std::filesystem::path& models_dir) {
    std::vector<std::wstring> entries;
    const EnvStringsGuard env_guard(::GetEnvironmentStringsW());
    if (env_guard.raw != nullptr) {
        const wchar_t* cursor = env_guard.raw;
        while (*cursor != L'\0') {
            const std::wstring entry(cursor);
            cursor += entry.size() + 1U;

            const std::size_t eq_pos = entry.find(L'=');
            if (eq_pos == std::wstring::npos) {
                continue;
            }
            if (eq_pos == 0U) {
                // Preserve Windows per-drive current-directory entries (=C:=...).
                entries.push_back(entry);
                continue;
            }

            const std::string key_lower = to_lower_ascii(
                wide_to_utf8(std::wstring_view(entry.data(), eq_pos)));
            if (key_lower == kEnvKeyOllamaHostLower ||
                key_lower == kEnvKeyOllamaKvCacheTypeLower) {
                continue;
            }
            if (!models_dir.empty() && key_lower == kEnvKeyOllamaModelsLower) {
                continue;
            }
            entries.push_back(entry);
        }
    }

    entries.push_back(std::wstring(kOllamaHostEnvPrefix) +
                      std::to_wstring(port));
    if (!models_dir.empty()) {
        entries.push_back(std::wstring(kOllamaModelsEnvPrefix) +
                          models_dir.wstring());
    }

    auto env_key_view = [](const std::wstring& entry) noexcept
        -> std::wstring_view {
        const std::size_t eq = entry.find(L'=', 1U);
        return eq == std::wstring::npos
                   ? std::wstring_view(entry)
                   : std::wstring_view(entry.data(), eq);
    };

    std::sort(entries.begin(), entries.end(),
              [&env_key_view](const std::wstring& lhs,
                              const std::wstring& rhs) {
                  const std::wstring_view lk = env_key_view(lhs);
                  const std::wstring_view rk = env_key_view(rhs);
                  return ::CompareStringOrdinal(
                             lk.data(), static_cast<int>(lk.size()),
                             rk.data(), static_cast<int>(rk.size()),
                             TRUE) == CSTR_LESS_THAN;
              });

    std::vector<wchar_t> block;
    std::size_t total_chars = 1U;
    for (const std::wstring& entry : entries) {
        total_chars += entry.size() + 1U;
    }
    block.reserve(total_chars);
    for (const std::wstring& entry : entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    if (block.empty()) {
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

static Result<std::uint16_t> allocate_ephemeral_loopback_port() {
    try {
        asio::io_context ioc;
        tcp::acceptor acceptor(ioc);
        beast::error_code ec;
        const tcp::endpoint loopback(
            asio::ip::make_address_v4(std::string(kLoopbackIp)), 0);
        acceptor.open(loopback.protocol(), ec);
        if (ec) {
            return Result<std::uint16_t>::failure(
                ErrorCode::NetworkError,
                "failed to open loopback socket for ephemeral Ollama port: " +
                    ec.message());
        }
        BOOL exclusive = TRUE;
        (void)::setsockopt(acceptor.native_handle(), SOL_SOCKET,
                           SO_EXCLUSIVEADDRUSE,
                           reinterpret_cast<const char*>(&exclusive),
                           sizeof(exclusive));
        acceptor.bind(loopback, ec);
        if (ec) {
            return Result<std::uint16_t>::failure(
                ErrorCode::NetworkError,
                "failed to bind 127.0.0.1:0 for ephemeral Ollama port: " +
                    ec.message());
        }
        const std::uint16_t port = acceptor.local_endpoint(ec).port();
        if (ec || port == 0U) {
            return Result<std::uint16_t>::failure(
                ErrorCode::NetworkError,
                "failed to read ephemeral loopback port: " + ec.message());
        }
        acceptor.close(ec);
        return Result<std::uint16_t>::success(port);
    } catch (const std::exception& ex) {
        return Result<std::uint16_t>::failure(
            ErrorCode::NetworkError,
            std::string("ephemeral loopback port allocation failed: ") +
                ex.what());
    }
}

class BeastLocalHttpClient final : public ILocalHttpClient {
public:
    Result<LocalHttpResponse> get(std::string_view host,
                                  std::uint16_t port,
                                  std::string_view target,
                                  int timeout_sec) override {
        return send_request(http::verb::get, host, port, target, {},
                            timeout_sec);
    }

    Result<LocalHttpResponse> post_json(std::string_view host,
                                        std::uint16_t port,
                                        std::string_view target,
                                        std::string_view json_body,
                                        int timeout_sec) override {
        return send_request(http::verb::post, host, port, target, json_body,
                            timeout_sec);
    }

private:
    static Result<LocalHttpResponse> send_request(http::verb verb,
                                                  std::string_view host,
                                                  std::uint16_t port,
                                                  std::string_view target,
                                                  std::string_view json_body,
                                                  int timeout_sec) {
        const int effective_timeout_s = std::max(kMinTimeoutSec, timeout_sec);
        const int effective_connect_s =
            std::min(kConnectTimeoutSec, effective_timeout_s);
        const std::string_view clean_host = strip_ipv6_brackets(host);

        try {
            asio::io_context ioc;
            beast::error_code addr_ec;
            const asio::ip::address parsed_ip =
                asio::ip::make_address(std::string(clean_host), addr_ec);

            tcp::resolver::results_type resolved_endpoints;
            if (addr_ec) {
                tcp::resolver resolver(ioc);
                asio::steady_timer resolve_timer(ioc);
                beast::error_code resolve_ec;
                bool resolve_done = false;
                bool resolve_timed_out = false;

                resolve_timer.expires_after(
                    std::chrono::seconds(effective_connect_s));
                resolve_timer.async_wait([&](const beast::error_code& tec) {
                    if (!tec && !resolve_done) {
                        resolve_timed_out = true;
                        resolver.cancel();
                    }
                });

                resolver.async_resolve(
                    std::string(clean_host), std::to_string(port),
                    [&](const beast::error_code& ec,
                        tcp::resolver::results_type eps) {
                        resolve_ec = ec;
                        resolved_endpoints = std::move(eps);
                        resolve_done = true;
                        resolve_timer.cancel();
                    });

                ioc.restart();
                ioc.run();

                if (resolve_timed_out || !resolve_done || resolve_ec) {
                    const std::string msg = resolve_timed_out
                                                ? std::string("timed out")
                                                : resolve_ec.message();
                    return Result<LocalHttpResponse>::failure(
                        ErrorCode::NetworkError,
                        "failed to resolve local Ollama host '" +
                            std::string(clean_host) + "': " + msg);
                }
            }

            beast::tcp_stream stream(ioc);
            stream.expires_after(std::chrono::seconds(effective_connect_s));
            beast::error_code connect_ec;
            bool connect_done = false;
            if (!addr_ec) {
                stream.async_connect(
                    tcp::endpoint(parsed_ip, port),
                    [&](const beast::error_code& ec) {
                        connect_ec = ec;
                        connect_done = true;
                    });
            } else {
                stream.async_connect(
                    resolved_endpoints,
                    [&](const beast::error_code& ec, const tcp::endpoint&) {
                        connect_ec = ec;
                        connect_done = true;
                    });
            }
            ioc.restart();
            ioc.run();
            if (!connect_done || connect_ec) {
                return Result<LocalHttpResponse>::failure(
                    ErrorCode::NetworkError,
                    "failed to connect to local Ollama at " +
                        format_http_base_url(clean_host, port) + ": " +
                        connect_ec.message());
            }

            http::request<http::string_body> req{
                verb, beast::string_view(target.data(), target.size()),
                kHttpVersion11};
            req.set(http::field::host, format_host_header(clean_host, port));
            req.set(http::field::user_agent,
                    beast::string_view(kUserAgentHeader.data(),
                                       kUserAgentHeader.size()));
            req.set(http::field::connection, "close");
            if (verb == http::verb::post) {
                req.set(http::field::content_type,
                        beast::string_view(kJsonContentType.data(),
                                           kJsonContentType.size()));
                req.body().assign(json_body.data(), json_body.size());
                req.prepare_payload();
            }

            stream.expires_after(std::chrono::seconds(effective_timeout_s));
            beast::error_code write_ec;
            bool write_done = false;
            http::async_write(stream, req,
                              [&](const beast::error_code& ec, std::size_t) {
                                  write_ec = ec;
                                  write_done = true;
                              });
            ioc.restart();
            ioc.run();
            if (!write_done || write_ec) {
                return Result<LocalHttpResponse>::failure(
                    ErrorCode::NetworkError,
                    "HTTP write to local Ollama failed: " + write_ec.message());
            }

            beast::flat_buffer buffer;
            http::response_parser<http::string_body> parser;
            parser.body_limit(kMaxResponseBodyBytes);
            stream.expires_after(std::chrono::seconds(effective_timeout_s));
            beast::error_code read_ec;
            bool read_done = false;
            http::async_read(stream, buffer, parser,
                             [&](const beast::error_code& ec, std::size_t) {
                                 read_ec = ec;
                                 read_done = true;
                             });
            ioc.restart();
            ioc.run();
            if (!read_done || read_ec) {
                return Result<LocalHttpResponse>::failure(
                    ErrorCode::NetworkError,
                    "HTTP read from local Ollama failed: " + read_ec.message());
            }

            http::response<http::string_body> res = parser.release();
            beast::error_code shutdown_ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, shutdown_ec);

            LocalHttpResponse out;
            out.status_code = static_cast<int>(res.result_int());
            out.body = std::move(res.body());
            return Result<LocalHttpResponse>::success(std::move(out));
        } catch (const std::exception& ex) {
            return Result<LocalHttpResponse>::failure(
                ErrorCode::NetworkError,
                std::string("local HTTP transport error: ") + ex.what());
        }
    }
};

struct ProcThreadAttrListGuard {
    explicit ProcThreadAttrListGuard(LPPROC_THREAD_ATTRIBUTE_LIST p) noexcept
        : list(p) {}
    ~ProcThreadAttrListGuard() {
        if (list != nullptr) {
            ::DeleteProcThreadAttributeList(list);
        }
    }
    ProcThreadAttrListGuard(const ProcThreadAttrListGuard&) = delete;
    ProcThreadAttrListGuard& operator=(const ProcThreadAttrListGuard&) = delete;

    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
};

static std::filesystem::path normalize_win32_abs_path(
    const std::filesystem::path& path) {
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::path abs_path = std::filesystem::absolute(path, ec);
    if (ec || abs_path.empty()) {
        abs_path = path;
    }
    abs_path.make_preferred();
    return abs_path;
}

class ManagedOllamaServer {
public:
    static Result<ManagedOllamaServer> start(
        const std::filesystem::path& ollama_exe,
        const std::filesystem::path& models_dir,
        std::uint16_t port) {
        const std::filesystem::path abs_exe =
            normalize_win32_abs_path(ollama_exe);
        const std::filesystem::path abs_models =
            normalize_win32_abs_path(models_dir);

        UniqueWinHandle job(::CreateJobObjectW(nullptr, nullptr));
        if (!job.valid()) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "CreateJobObjectW failed: " +
                    format_win32_error(::GetLastError()));
        }

        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit_info{};
        limit_info.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (::SetInformationJobObject(job.get(),
                                      JobObjectExtendedLimitInformation,
                                      &limit_info, sizeof(limit_info)) == 0) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "SetInformationJobObject(KILL_ON_JOB_CLOSE) failed: " +
                    format_win32_error(::GetLastError()));
        }

        SECURITY_ATTRIBUTES nul_sa{};
        nul_sa.nLength = sizeof(nul_sa);
        nul_sa.bInheritHandle = TRUE;
        UniqueWinHandle nul_handle(::CreateFileW(
            L"NUL", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &nul_sa, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!nul_handle.valid()) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "failed to open NUL device for ollama.exe stdio redirection: " +
                    format_win32_error(::GetLastError()));
        }

        SIZE_T attr_size = 0;
        (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        if (attr_size == 0) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "InitializeProcThreadAttributeList size query failed: " +
                    format_win32_error(::GetLastError()));
        }
        std::vector<std::uint8_t> attr_storage(attr_size, 0U);
        auto* const attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
            attr_storage.data());
        if (::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) ==
            0) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "InitializeProcThreadAttributeList failed: " +
                    format_win32_error(::GetLastError()));
        }
        const ProcThreadAttrListGuard attr_guard(attr_list);

        HANDLE inherited_nul = nul_handle.get();
        if (::UpdateProcThreadAttribute(
                attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherited_nul,
                sizeof(inherited_nul), nullptr, nullptr) == 0) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "UpdateProcThreadAttribute(HANDLE_LIST) failed: " +
                    format_win32_error(::GetLastError()));
        }

        std::wstring cmd_str = L"\"" + abs_exe.wstring() + L"\" serve";
        std::vector<wchar_t> cmd_buf(cmd_str.begin(), cmd_str.end());
        cmd_buf.push_back(L'\0');

        std::vector<wchar_t> env_block =
            build_child_environment_block(port, abs_models);

        const std::wstring work_dir = abs_exe.parent_path().wstring();
        const wchar_t* const work_dir_ptr =
            work_dir.empty() ? nullptr : work_dir.c_str();

        STARTUPINFOEXW startup_ex{};
        startup_ex.StartupInfo.cb = sizeof(startup_ex);
        startup_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup_ex.StartupInfo.hStdInput = inherited_nul;
        startup_ex.StartupInfo.hStdOutput = inherited_nul;
        startup_ex.StartupInfo.hStdError = inherited_nul;
        startup_ex.lpAttributeList = attr_list;

        PROCESS_INFORMATION proc_info{};
        const DWORD creation_flags = CREATE_SUSPENDED | CREATE_NO_WINDOW |
                                     CREATE_UNICODE_ENVIRONMENT |
                                     EXTENDED_STARTUPINFO_PRESENT;
        const BOOL created = ::CreateProcessW(
            abs_exe.c_str(), cmd_buf.data(), nullptr, nullptr,
            TRUE, creation_flags, env_block.data(), work_dir_ptr,
            &startup_ex.StartupInfo, &proc_info);
        if (created == 0) {
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "failed to launch '" + wide_to_utf8(abs_exe.wstring()) +
                    " serve': " + format_win32_error(::GetLastError()));
        }

        UniqueWinHandle process_handle(proc_info.hProcess);
        UniqueWinHandle thread_handle(proc_info.hThread);

        if (::AssignProcessToJobObject(job.get(), process_handle.get()) == 0) {
            const DWORD err = ::GetLastError();
            ::TerminateProcess(process_handle.get(), kTerminateFallbackExitCode);
            ::WaitForSingleObject(process_handle.get(), kEarlyAbortWaitMs);
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "AssignProcessToJobObject failed for ollama.exe: " +
                    format_win32_error(err));
        }

        if (::ResumeThread(thread_handle.get()) == kResumeThreadFailure) {
            const DWORD err = ::GetLastError();
            ::TerminateProcess(process_handle.get(), kTerminateFallbackExitCode);
            ::WaitForSingleObject(process_handle.get(), kEarlyAbortWaitMs);
            return Result<ManagedOllamaServer>::failure(
                ErrorCode::IoError,
                "ResumeThread failed for ollama.exe: " +
                    format_win32_error(err));
        }

        return Result<ManagedOllamaServer>::success(ManagedOllamaServer(
            std::move(job), std::move(process_handle)));
    }

    ~ManagedOllamaServer() { stop(); }

    ManagedOllamaServer(ManagedOllamaServer&&) noexcept = default;
    ManagedOllamaServer& operator=(ManagedOllamaServer&& other) noexcept {
        if (this != &other) {
            stop();
            job_handle_ = std::move(other.job_handle_);
            process_handle_ = std::move(other.process_handle_);
        }
        return *this;
    }

    ManagedOllamaServer(const ManagedOllamaServer&) = delete;
    ManagedOllamaServer& operator=(const ManagedOllamaServer&) = delete;

    bool has_exited(DWORD* exit_code_out = nullptr) const noexcept {
        if (!process_handle_.valid()) {
            return true;
        }
        if (::WaitForSingleObject(process_handle_.get(), kZeroWaitMs) !=
            WAIT_OBJECT_0) {
            return false;
        }
        if (exit_code_out != nullptr) {
            DWORD code = 0;
            if (::GetExitCodeProcess(process_handle_.get(), &code) != 0) {
                *exit_code_out = code;
            }
        }
        return true;
    }

    void stop() noexcept {
        const auto stop_deadline = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(kShutdownWaitMs);
        if (job_handle_.valid()) {
            (void)::TerminateJobObject(job_handle_.get(), 0U);
            if (process_handle_.valid()) {
                (void)::WaitForSingleObject(process_handle_.get(),
                                            kShutdownWaitMs);
            }
            while (std::chrono::steady_clock::now() < stop_deadline) {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
                if (::QueryInformationJobObject(
                        job_handle_.get(),
                        JobObjectBasicAccountingInformation, &acct,
                        sizeof(acct), nullptr) == 0 ||
                    acct.ActiveProcesses == 0U) {
                    break;
                }
                ::Sleep(kJobRundownPollMs);
            }
            job_handle_.reset();
        }
        if (process_handle_.valid()) {
            if (::WaitForSingleObject(process_handle_.get(), kZeroWaitMs) !=
                WAIT_OBJECT_0) {
                (void)::TerminateProcess(process_handle_.get(),
                                         kTerminateFallbackExitCode);
                (void)::WaitForSingleObject(process_handle_.get(),
                                            kEarlyAbortWaitMs);
            }
            process_handle_.reset();
        }
    }

private:
    ManagedOllamaServer(UniqueWinHandle job, UniqueWinHandle process) noexcept
        : job_handle_(std::move(job)), process_handle_(std::move(process)) {}

    UniqueWinHandle job_handle_;
    UniqueWinHandle process_handle_;
};

static std::string build_unload_payload(std::string_view model) {
    boost::json::object root;
    root["model"] = boost::json::string_view(model.data(), model.size());
    root["stream"] = false;
    root["keep_alive"] = 0;
    root["messages"] = boost::json::array{};
    return boost::json::serialize(root);
}

}  // namespace

ILocalHttpClient::~ILocalHttpClient() = default;

struct OllamaClient::Impl {
    OllamaClientOptions options;
    std::unique_ptr<BeastLocalHttpClient> owned_http;
    std::unique_ptr<SystemClock> owned_clock;
    std::unique_ptr<NullLogSink> owned_log;
    ILocalHttpClient* http = nullptr;
    IClock* clock = nullptr;
    ILogSink* log = nullptr;

    std::string host;
    std::uint16_t port = 0;
    std::string endpoint_url;
    std::string resolved_model;
    std::unique_ptr<ManagedOllamaServer> managed_server;
    bool has_generated = false;

    ~Impl() {
        if (!managed_server) {
            return;
        }
        try {
            if (has_generated && !resolved_model.empty() && http != nullptr &&
                !managed_server->has_exited()) {
                const std::string payload = build_unload_payload(resolved_model);
                (void)http->post_json(host, port, kOllamaChatTarget, payload,
                                      kUnloadTimeoutSec);
            }
        } catch (...) {
        }
        managed_server->stop();
    }

    Result<LlmResponse> generate(const LlmRequest& request) {
        if (managed_server) {
            DWORD exit_code = 0;
            if (managed_server->has_exited(&exit_code)) {
                return Result<LlmResponse>::failure(
                    ErrorCode::NetworkError,
                    "managed local ollama.exe exited unexpectedly (exit code " +
                        std::to_string(exit_code) + ")");
            }
        }

        const std::string payload = build_ollama_chat_request(
            resolved_model, request, options.chat_options);
        const int effective_read_s =
            options.read_timeout_sec > 0 ? options.read_timeout_sec
                                         : kDefaultOllamaReadTimeoutSec;
        has_generated = true;

        Result<LocalHttpResponse> resp = http->post_json(
            host, port, kOllamaChatTarget, payload, effective_read_s);
        if (!resp.is_ok()) {
            return Result<LlmResponse>::failure(resp.status());
        }
        return parse_ollama_chat_response(resp.value().body,
                                          resp.value().status_code);
    }
};

OllamaClient::OllamaClient(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

OllamaClient::~OllamaClient() = default;
OllamaClient::OllamaClient(OllamaClient&&) noexcept = default;
OllamaClient& OllamaClient::operator=(OllamaClient&&) noexcept = default;

Result<OllamaClient> OllamaClient::create(OllamaClientOptions options) {
    auto impl = std::make_unique<Impl>();
    impl->options = std::move(options);

    if (impl->options.http_client != nullptr) {
        impl->http = impl->options.http_client;
    } else {
        impl->owned_http = std::make_unique<BeastLocalHttpClient>();
        impl->http = impl->owned_http.get();
    }

    if (impl->options.clock != nullptr) {
        impl->clock = impl->options.clock;
    } else {
        impl->owned_clock = std::make_unique<SystemClock>();
        impl->clock = impl->owned_clock.get();
    }

    if (impl->options.log_sink != nullptr) {
        impl->log = impl->options.log_sink;
    } else {
        impl->owned_log = std::make_unique<NullLogSink>();
        impl->log = impl->owned_log.get();
    }

    const std::string requested_override =
        std::string(trim_ascii_view(impl->options.requested_model));
    const std::string effective_requested_model =
        !requested_override.empty()
            ? requested_override
            : std::string(trim_ascii_view(impl->options.spec.pinned_model));

    std::vector<std::string> installed_models;

    if (impl->options.spec.mode == OllamaLaunchMode::RemoteUrl) {
        if (impl->options.spec.host.empty() || impl->options.spec.port == 0U) {
            return Result<OllamaClient>::failure(
                ErrorCode::InvalidArgument,
                "RemoteUrl Ollama spec must provide a non-empty host and "
                "non-zero port");
        }
        impl->host = impl->options.spec.host;
        impl->port = impl->options.spec.port;
        impl->endpoint_url =
            impl->options.spec.base_url.empty()
                ? format_http_base_url(impl->host, impl->port)
                : impl->options.spec.base_url;

        const int effective_read_s =
            impl->options.read_timeout_sec > 0
                ? impl->options.read_timeout_sec
                : kDefaultOllamaReadTimeoutSec;
        const int tags_timeout_s =
            std::min(kTagsQueryTimeoutSec, effective_read_s);

        Result<LocalHttpResponse> tags_resp = impl->http->get(
            impl->host, impl->port, kOllamaTagsTarget, tags_timeout_s);
        if (!tags_resp.is_ok()) {
            return Result<OllamaClient>::failure(tags_resp.status());
        }
        Result<std::vector<std::string>> parsed_tags =
            parse_ollama_tags_response(tags_resp.value().body,
                                       tags_resp.value().status_code);
        if (!parsed_tags.is_ok()) {
            return Result<OllamaClient>::failure(parsed_tags.status());
        }
        installed_models = std::move(parsed_tags.value());
    } else {
        if (impl->options.spec.ollama_exe.empty()) {
            return Result<OllamaClient>::failure(
                ErrorCode::InvalidArgument,
                "ManagedProcess Ollama spec must provide a non-empty "
                "ollama_exe path");
        }

        const int startup_timeout_ms =
            impl->options.startup_timeout_ms > 0
                ? impl->options.startup_timeout_ms
                : kDefaultOllamaStartupTimeoutMs;
        const auto start_tp = std::chrono::steady_clock::now();
        std::int64_t virtual_elapsed_ms = 0;
        auto elapsed_ms_now = [&]() noexcept -> std::int64_t {
            const auto wall_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_tp)
                    .count();
            return std::max<std::int64_t>(wall_ms, virtual_elapsed_ms);
        };

        std::string last_error;
        DWORD last_exit_code = 0;
        bool saw_premature_exit = false;
        bool ready = false;

        for (std::size_t attempt = 0;
             attempt < kMaxManagedSpawnAttempts && !ready; ++attempt) {
            Result<std::uint16_t> port_res = allocate_ephemeral_loopback_port();
            if (!port_res.is_ok()) {
                return Result<OllamaClient>::failure(port_res.status());
            }

            impl->host = std::string(kLoopbackIp);
            impl->port = port_res.value();
            impl->endpoint_url = format_http_base_url(impl->host, impl->port);
            impl->log->info("Starting managed local Ollama server on " +
                            impl->endpoint_url);

            Result<ManagedOllamaServer> server_res = ManagedOllamaServer::start(
                impl->options.spec.ollama_exe, impl->options.spec.models_dir,
                impl->port);
            if (!server_res.is_ok()) {
                return Result<OllamaClient>::failure(server_res.status());
            }
            impl->managed_server = std::make_unique<ManagedOllamaServer>(
                std::move(server_res.value()));

            bool child_exited_early = false;
            while (true) {
                DWORD exit_code = 0;
                if (impl->managed_server->has_exited(&exit_code)) {
                    last_exit_code = exit_code;
                    saw_premature_exit = true;
                    child_exited_early = true;
                    break;
                }

                Result<LocalHttpResponse> tags_resp = impl->http->get(
                    impl->host, impl->port, kOllamaTagsTarget,
                    kReadinessProbeTimeoutSec);
                if (tags_resp.is_ok()) {
                    Result<std::vector<std::string>> parsed_tags =
                        parse_ollama_tags_response(
                            tags_resp.value().body,
                            tags_resp.value().status_code);
                    if (parsed_tags.is_ok()) {
                        installed_models = std::move(parsed_tags.value());
                        ready = true;
                        break;
                    }
                    last_error = parsed_tags.error_message();
                } else {
                    last_error = tags_resp.error_message();
                }

                if (impl->managed_server->has_exited(&exit_code)) {
                    last_exit_code = exit_code;
                    saw_premature_exit = true;
                    child_exited_early = true;
                    break;
                }

                const std::int64_t remaining_ms =
                    static_cast<std::int64_t>(startup_timeout_ms) -
                    elapsed_ms_now();
                if (remaining_ms <= 0) {
                    break;
                }
                const std::int64_t sleep_ms = std::min<std::int64_t>(
                    kDefaultOllamaPollIntervalMs,
                    std::max<std::int64_t>(1, remaining_ms));
                impl->clock->sleep_for(std::chrono::milliseconds(sleep_ms));
                virtual_elapsed_ms += sleep_ms;
            }

            if (ready) {
                break;
            }

            impl->managed_server->stop();
            impl->managed_server.reset();

            if (!child_exited_early ||
                elapsed_ms_now() >= static_cast<std::int64_t>(startup_timeout_ms)) {
                break;
            }
        }

        if (!ready) {
            if (saw_premature_exit) {
                return Result<OllamaClient>::failure(
                    ErrorCode::IoError,
                    "managed local ollama.exe exited prematurely during "
                    "startup (exit code " +
                        std::to_string(last_exit_code) + ")");
            }
            return Result<OllamaClient>::failure(
                ErrorCode::NetworkError,
                "timed out waiting for local Ollama server at " +
                    impl->endpoint_url + " after " +
                    std::to_string(startup_timeout_ms) + " ms" +
                    (last_error.empty() ? std::string{} : (": " + last_error)));
        }
    }

    Result<std::string> selected_model =
        select_ollama_model(installed_models, effective_requested_model);
    if (!selected_model.is_ok()) {
        return Result<OllamaClient>::failure(selected_model.status());
    }
    impl->resolved_model = std::move(selected_model.value());
    impl->log->info("Local Ollama ready (" + impl->endpoint_url + ", model: " +
                    impl->resolved_model + ")");

    return Result<OllamaClient>::success(OllamaClient(std::move(impl)));
}

Result<LlmResponse> OllamaClient::generate(const LlmRequest& request) {
    if (!impl_) {
        return Result<LlmResponse>::failure(
            ErrorCode::InvalidArgument,
            "OllamaClient instance is moved-from");
    }
    return impl_->generate(request);
}

const std::string& OllamaClient::resolved_model() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->resolved_model : kEmpty;
}

const std::string& OllamaClient::endpoint_url() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->endpoint_url : kEmpty;
}

}  // namespace spot_checker
