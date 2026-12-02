#include "network/event_stream.hpp"
#include "tangerine_product.h"
#include <array>
#include <algorithm>

namespace tangerine {
namespace {

struct EventHandle {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~EventHandle() { if (handle) CloseHandle(handle); }
};

// WinHTTP can still be using the read buffer when shutdown cancels a read.
// HANDLE_CLOSING is the final callback for this request.
struct EventRequest {
    EventHandle completed, closed;
    std::array<char, 8192> buffer{};
    DWORD status = 0, length = 0;
    InternetHandle request;
    bool watching = false;
    static void CALLBACK callback(HINTERNET, DWORD_PTR context, DWORD notification, LPVOID info, DWORD size) {
        auto* self = reinterpret_cast<EventRequest*>(context);
        if (!self) return;
        if (notification == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) SetEvent(self->closed.handle);
        else {
            self->status = notification;
            self->length = notification == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE ? *static_cast<DWORD*>(info) : size;
            SetEvent(self->completed.handle);
        }
    }
    ~EventRequest() {
        request.reset();
        if (watching) WaitForSingleObject(closed.handle, INFINITE);
    }
    bool wait(BOOL submitted, HANDLE stop, DWORD expected) {
        if (!submitted && GetLastError() != ERROR_IO_PENDING) throw ConnectionError("The event connection failed.");
        HANDLE handles[] = {stop, completed.handle};
        auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0) return false;
        if (result != WAIT_OBJECT_0 + 1 || status != expected) throw ConnectionError("The event connection closed.");
        return true;
    }
};

} // namespace

bool readEventStream(const std::wstring& host, INTERNET_PORT port, bool secure, const std::wstring& target,
                     const std::wstring& headers, HANDLE stop,
                     const std::function<void(const std::string&, const std::string&)>& receive) {
    InternetHandle session(WinHttpOpen(L"ml_tangerinestream/" TS_VERSION_STRING, WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
    if (!session || !WinHttpSetTimeouts(session.get(), 3000, 4000, 4000, 45000))
        throw ConnectionError("Could not open the event connection.");
    InternetHandle origin(WinHttpConnect(session.get(), host.c_str(), port, 0));
    if (!origin) throw ConnectionError("Could not connect to the event server.");
    EventRequest stream;
    stream.request.reset(WinHttpOpenRequest(origin.get(), L"GET", target.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_ESCAPE_DISABLE | (secure ? WINHTTP_FLAG_SECURE : 0)));
    auto request = stream.request.get();
    DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&stream);
    if (!request || !stream.completed.handle || !stream.closed.handle ||
        !WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)) ||
        !WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
        WinHttpSetStatusCallback(request, EventRequest::callback, WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE |
            WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE | WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE | WINHTTP_CALLBACK_FLAG_READ_COMPLETE |
            WINHTTP_CALLBACK_FLAG_REQUEST_ERROR | WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
        throw ConnectionError("Could not subscribe to library events.");
    stream.watching = true;
    if (!stream.wait(WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(headers.size()),
            nullptr, 0, 0, context), stop, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE) ||
        !stream.wait(WinHttpReceiveResponse(request, nullptr), stop, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE)) return true;
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            nullptr, &status, &size, nullptr)) throw ConnectionError("Could not read the event status.");
    if (status == 403 || status == 404 || status == 405 || status == 501) return false;
    if (status != 200) throw ConnectionError("The server rejected the event subscription.");
    wchar_t type[128]{};
    size = sizeof(type);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_TYPE, nullptr, type, &size, nullptr) ||
        _wcsnicmp(type, L"text/event-stream", 17)) return false;

    std::string pending, event, data;
    while (stream.wait(WinHttpQueryDataAvailable(request, nullptr), stop, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE)) {
        if (!stream.length || !stream.wait(WinHttpReadData(request, stream.buffer.data(),
                std::min<DWORD>(stream.length, stream.buffer.size()), nullptr), stop, WINHTTP_CALLBACK_STATUS_READ_COMPLETE) ||
            !stream.length) break;
        pending.append(stream.buffer.data(), stream.length);
        size_t start = 0, end;
        while ((end = pending.find('\n', start)) != pending.npos) {
            auto line = std::string_view(pending).substr(start, end - start);
            start = end + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty()) {
                if (!data.empty()) receive(event, data);
                event.clear();
                data.clear();
                continue;
            }
            auto colon = line.find(':');
            if (colon == line.npos) continue;
            auto value = line.substr(colon + 1);
            if (!value.empty() && value.front() == ' ') value.remove_prefix(1);
            if (line.substr(0, colon) == "event") event.assign(value);
            if (line.substr(0, colon) == "data") {
                if (!data.empty()) data += '\n';
                data.append(value);
            }
        }
        pending.erase(0, start);
        if (pending.size() + event.size() + data.size() > MiB) throw Error("Library notification is too large.");
    }
    return true;
}
} // namespace tangerine
