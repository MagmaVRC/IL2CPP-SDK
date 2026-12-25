#pragma once
#ifndef UNIX_USE
#  error "<unix/web.hpp> is included by <unix/module.hpp>; include that instead"
#endif

#include <filesystem>
#include <fstream>

namespace UNIx {

/// <summary>What Fetch sends.</summary>
struct WebRequest {
    /// <summary>http or https.</summary>
    std::string Url;
    std::string Method = "GET";
    std::vector<std::pair<std::string, std::string>> Headers;
    std::string Body;
    /// <summary>Seconds for all of it, redirects included.</summary>
    double Timeout = 30;
    /// <summary>A larger answer fails.</summary>
    uint64_t MaxBytes = 16u << 20;
    /// <summary>Up to five redirects. Another site gets your Headers too, except Authorization and Cookie. False gives you the redirect itself.</summary>
    bool FollowRedirects = true;
};

/// <summary>What came back.</summary>
struct WebAnswer {
    /// <summary>The HTTP status, or 0 when no answer arrived.</summary>
    int Status = 0;
    std::string Body;
    std::vector<std::pair<std::string, std::string>> Headers;
    /// <summary>Why no answer arrived, for example "TIMEOUT". Empty when the server answered, whatever its status.</summary>
    std::string Error;

    /// <summary>True for a status from 200 to 299.</summary>
    [[nodiscard]] bool Ok() const noexcept { return Status >= 200 && Status < 300; }
    /// <returns>The value of a header, upper and lower case being the same, or an empty text.</returns>
    [[nodiscard]] std::string_view Header(std::string_view name) const noexcept {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
        for (const auto& [key, value] : Headers) {
            if (key.size() != name.size()) continue;
            std::size_t i = 0;
            while (i < name.size() && lower(key[i]) == lower(name[i])) ++i;
            if (i == name.size()) return value;
        }
        return {};
    }
    /// <summary>Writes the body to a file, which is either complete or as it was before. Makes missing folders. Use it on a worker
    /// thread.</summary>
    /// <returns>False when the answer is not Ok or the file could not be written.</returns>
    bool SaveTo(const std::filesystem::path& file) const {
        if (!Ok()) return false;
        std::error_code error;
        if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), error);
        std::filesystem::path part = file;
        part += ".part";
        bool written = false;
        {
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            written = out && out.write(Body.data(), static_cast<std::streamsize>(Body.size())) && out.flush();
        }
        if (written) {
            std::filesystem::rename(part, file, error);
            written = !error;
        }
        if (!written) std::filesystem::remove(part, error);
        return written;
    }
};

namespace detail {

inline void TakeAnswer(WebAnswer& answer, const unix_web_result& result) {
    answer.Status = result.status;
    answer.Error.assign(result.error.data ? result.error.data : "", result.error.size);
    if (result.body) answer.Body.assign(static_cast<const char*>(result.body), static_cast<std::size_t>(result.body_size));
    for (std::string_view rest(result.headers.data ? result.headers.data : "", result.headers.size); !rest.empty();) {
        const std::string_view line = rest.substr(0, rest.find('\n'));
        rest.remove_prefix((std::min)(line.size() + 1, rest.size()));
        if (const std::size_t colon = line.find(": "); colon != std::string_view::npos)
            answer.Headers.emplace_back(line.substr(0, colon), line.substr(colon + 2));
    }
}
template <class = void> uint64_t SendRequest(const WebRequest& request, unix_cb_web done, void* ud) {
    UNIX_USE(web, send);
    std::string headers;
    for (const auto& [name, value] : request.Headers) headers.append(name).append(": ").append(value).append("\n");
    unix_web_desc desc{};
    desc.size = sizeof(desc);
    desc.method = Sv(request.Method);
    desc.url = Sv(request.Url);
    desc.headers = Sv(headers);
    desc.body = request.Body.data();
    desc.body_size = request.Body.size();
    desc.timeout = request.Timeout;
    desc.max_bytes = request.MaxBytes;
    if (!request.FollowRedirects) desc.flags |= unix_web_no_redirects;
    return g_d.web_send(g_self, &desc, done, ud);
}

class WebWait : Waiter {
public:
    explicit WebWait(WebRequest request) : m_request(std::move(request)) {}
    WebWait(WebWait&& other) noexcept : Waiter(std::move(other)), m_request(std::move(other.m_request)) {}
    ~WebWait() { if (m_token) g_d.web_cancel(g_self, m_token); }

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    template <class P> bool await_suspend(std::coroutine_handle<P> self) {
        UNIX_USE(web, cancel);
        Park(self);
        m_token = SendRequest(m_request, [](void* ud, const unix_web_result* result) {
            auto* wait = static_cast<WebWait*>(ud);
            wait->m_token = 0;
            TakeAnswer(wait->m_answer, *result);
            wait->Continue();
        }, this);
        if (m_token) return true;
        m_answer.Error = "REFUSED";
        return false;
    }
    WebAnswer await_resume() { return std::move(m_answer); }

private:
    WebRequest m_request;
    WebAnswer  m_answer;
    uint64_t   m_token = 0;
};

}   // namespace detail

/// <summary>Sends a web request and continues on the main thread with the answer: `const WebAnswer page = co_await Fetch("https://...")`.
/// It never throws: look at Ok() and Error. The request is cancelled when its task ends. Error is "REFUSED" for an address or header
/// that cannot be sent.</summary>
template <class = void> [[nodiscard]] auto Fetch(WebRequest request) { return detail::WebWait(std::move(request)); }
template <class = void> [[nodiscard]] auto Fetch(std::string url) {
    WebRequest request;
    request.Url = std::move(url);
    return detail::WebWait(std::move(request));
}
/// <summary>Fetch, and writes the body of an Ok answer to a file. Error is "FILE" when that failed.</summary>
template <class = void> Task<WebAnswer> FetchFile(WebRequest request, std::filesystem::path file) {
    WebAnswer answer = co_await Fetch(std::move(request));
    if (answer.Ok() && !co_await OnWorker([&] { return answer.SaveTo(file); })) answer.Error = "FILE";
    co_return answer;
}
/// <summary>Fetch for a job: sends the request and waits for the answer on this worker thread. Never on the main thread. Error is
/// "CANCELLED" when the job was stopped meanwhile.</summary>
template <class = void> [[nodiscard]] WebAnswer FetchNow(const JobControl& job, const WebRequest& request) {
    UNIX_USE(web, cancel);
    UNIX_USE(core, thread);
    struct Shared {
        std::mutex                  mutex;
        std::condition_variable_any arrived;
        bool                        done = false;
        WebAnswer                   answer;
    };
    WebAnswer refused;
    refused.Error = "REFUSED";
    if (detail::g_d.core_thread(detail::g_self) == unix_thread_unity_main) return refused;       // the answer arrives there
    const auto shared = std::make_shared<Shared>();
    auto held = std::make_unique<std::shared_ptr<Shared>>(shared);
    const uint64_t token = detail::SendRequest(request, [](void* ud, const unix_web_result* result) {
        const std::unique_ptr<std::shared_ptr<Shared>> own(static_cast<std::shared_ptr<Shared>*>(ud));
        {
            std::lock_guard<std::mutex> lock((*own)->mutex);
            detail::TakeAnswer((*own)->answer, *result);
            (*own)->done = true;
        }
        (*own)->arrived.notify_all();
    }, held.get());
    if (!token) return refused;
    std::unique_lock<std::mutex> lock(shared->mutex);
    if (shared->arrived.wait(lock, job.Token(), [&] { return shared->done; })) { (void)held.release(); return std::move(shared->answer); }
    lock.unlock();
    // When it cannot be cancelled any more, its callback runs and frees `held`.
    if (detail::g_d.web_cancel(detail::g_self, token) != unix_ok) (void)held.release();
    refused.Error = "CANCELLED";
    return refused;
}
template <class = void> [[nodiscard]] WebAnswer FetchNow(const JobControl& job, std::string url) {
    WebRequest request;
    request.Url = std::move(url);
    return FetchNow(job, request);
}

}   // namespace UNIx
