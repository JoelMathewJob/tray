#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <string>
#include <vector>
#include <map>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <sstream>
#include <algorithm>
#include <iostream>
#include <cstdint>
#include <cstdlib>

#pragma comment(lib, "Ws2_32.lib")

namespace httplib {

using Headers = std::map<std::string, std::string>;

namespace detail {
inline bool sendAll(SOCKET sock, const char* data, size_t len) {
    size_t sentTotal = 0;
    while (sentTotal < len) {
        size_t chunk = (std::min)(len - sentTotal, static_cast<size_t>(262144));
        int n = ::send(sock, data + sentTotal, static_cast<int>(chunk), 0);
        if (n <= 0) return false;
        sentTotal += static_cast<size_t>(n);
    }
    return true;
}

inline std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}
} // namespace detail

struct MultipartFormData {
    std::string name;
    std::string content;
    std::string filename;
    std::string content_type;
    std::wstring temp_file_path;
    uint64_t file_size = 0;
};

struct MultipartStreamFile {
    std::string name;
    std::wstring file_path;
    std::string filename;
    std::string content_type;
    uint64_t file_size = 0;
};

using MultipartFormDataItems = std::vector<MultipartFormData>;

struct Request {
    std::string method;
    std::string path;
    std::string body;
    std::string remote_addr;
    int remote_port = 0;
    std::map<std::string, std::string> headers;
    std::map<std::string, std::string> params;
    std::map<std::string, MultipartFormData> files;
    std::vector<MultipartFormData> file_list;

    bool has_file(const std::string& key) const {
        return files.find(key) != files.end();
    }

    const MultipartFormData& get_file_value(const std::string& key) const {
        static const MultipartFormData s_empty;
        auto it = files.find(key);
        if (it != files.end()) return it->second;
        return s_empty;
    }

    bool has_param(const std::string& key) const {
        return params.find(key) != params.end();
    }

    std::string get_param_value(const std::string& key) const {
        auto it = params.find(key);
        if (it != params.end()) return it->second;
        return "";
    }

    bool has_header(const std::string& key) const {
        return headers.find(key) != headers.end();
    }

    std::string get_header_value(const std::string& key) const {
        auto it = headers.find(key);
        if (it != headers.end()) return it->second;
        return "";
    }
};

struct Response {
    int status = 200;
    std::string body;
    std::map<std::string, std::string> headers;
    std::wstring stream_file_path;
    uint64_t stream_file_size = 0;

    void set_content(const std::string& s, const char* content_type) {
        stream_file_path.clear();
        stream_file_size = 0;
        body = s;
        headers["Content-Type"] = content_type ? content_type : "text/plain";
        headers["Content-Length"] = std::to_string(body.size());
    }

    void set_file_stream(const std::wstring& path, uint64_t size, const char* content_type) {
        body.clear();
        stream_file_path = path;
        stream_file_size = size;
        headers["Content-Type"] = content_type ? content_type : "application/octet-stream";
        headers["Content-Length"] = std::to_string(size);
    }

    void set_header(const std::string& key, const std::string& val) {
        headers[key] = val;
    }
};

using Handler = std::function<void(const Request&, Response&)>;
using UploadProgressCallback = std::function<void(uint64_t received, uint64_t total, const std::string& filename)>;

class Server {
private:
    std::map<std::string, Handler> m_getHandlers;
    std::map<std::string, Handler> m_postHandlers;
    std::atomic<bool> m_running{false};
    SOCKET m_listenSock = INVALID_SOCKET;
    std::mutex m_mutex;
    std::function<std::wstring()> m_tempDirProvider;
    UploadProgressCallback m_uploadProgressCb;
    std::atomic<uint64_t> m_tempFileSeq{1};

public:
    Server() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }

    ~Server() {
        stop();
        WSACleanup();
    }

    void Get(const std::string& pattern, Handler handler) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_getHandlers[pattern] = handler;
    }

    void Post(const std::string& pattern, Handler handler) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_postHandlers[pattern] = handler;
    }

    void set_upload_temp_dir_provider(std::function<std::wstring()> provider) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tempDirProvider = std::move(provider);
    }

    void set_upload_progress_callback(UploadProgressCallback cb) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_uploadProgressCb = std::move(cb);
    }

    void stop() {
        m_running = false;
        if (m_listenSock != INVALID_SOCKET) {
            closesocket(m_listenSock);
            m_listenSock = INVALID_SOCKET;
        }
    }

    int bind_to_any_port(const char* host, const std::vector<int>& candidate_ports) {
        for (int p : candidate_ports) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) continue;

            int opt = 1;
#ifdef SO_EXCLUSIVEADDRUSE
            setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif

            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(p));
            if (!host || strcmp(host, "0.0.0.0") == 0) {
                addr.sin_addr.s_addr = INADDR_ANY;
            } else {
                inet_pton(AF_INET, host, &addr.sin_addr);
            }

            if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != SOCKET_ERROR) {
                if (::listen(s, SOMAXCONN) != SOCKET_ERROR) {
                    sockaddr_in boundAddr = {};
                    int bLen = sizeof(boundAddr);
                    getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &bLen);
                    int actualPort = ntohs(boundAddr.sin_port);
                    m_listenSock = s;
                    return actualPort;
                }
            }
            closesocket(s);
        }
        return -1;
    }

    bool listen_after_bind() {
        if (m_listenSock == INVALID_SOCKET) return false;
        m_running = true;

        while (m_running) {
            sockaddr_in clientAddr = {};
            int clientLen = sizeof(clientAddr);
            SOCKET clientSock = accept(m_listenSock, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
            if (clientSock == INVALID_SOCKET) {
                if (!m_running) break;
                continue;
            }

            char ipStr[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));
            int clientPort = ntohs(clientAddr.sin_port);

            std::thread([this, clientSock, ipStr, clientPort]() {
                try {
                    handleConnection(clientSock, ipStr, clientPort);
                } catch (...) {}
                shutdown(clientSock, SD_SEND);
                closesocket(clientSock);
            }).detach();
        }

        return true;
    }

    bool listen(const char* host, int port) {
        std::vector<int> candidates = {port, 8088, 8090, 8880, 8000, 58080};
        int actual = bind_to_any_port(host, candidates);
        if (actual <= 0) return false;
        return listen_after_bind();
    }

private:
    std::wstring getUploadTempDir() {
        std::function<std::wstring()> prov;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            prov = m_tempDirProvider;
        }
        if (prov) return prov();
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring d = tmp;
        if (!d.empty() && d.back() == L'\\') d.pop_back();
        return d;
    }

    bool parseMultipartStreaming(SOCKET sock, std::string& buf, bool hasContentLength, uint64_t contentLength,
                                 Request& req, const std::string& boundary, std::vector<std::wstring>& createdTempFiles) {
        std::string delim = "--" + boundary;
        std::string searchStr = "\r\n" + delim;
        uint64_t bytesProcessedFromSock = buf.size();
        uint64_t remainingToRead = (hasContentLength && contentLength > buf.size()) ? (contentLength - buf.size()) : 0;
        if (!hasContentLength) remainingToRead = (std::numeric_limits<uint64_t>::max)();

        UploadProgressCallback progressCb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            progressCb = m_uploadProgressCb;
        }
        ULONGLONG lastProgressTick = 0;

        std::vector<char> recvTmp(65536);
        auto recvMore = [&]() -> bool {
            if (remainingToRead == 0) return false;
            size_t toRead = static_cast<size_t>((std::min)(remainingToRead, static_cast<uint64_t>(recvTmp.size())));
            int n = recv(sock, recvTmp.data(), static_cast<int>(toRead), 0);
            if (n <= 0) {
                remainingToRead = 0;
                return false;
            }
            buf.append(recvTmp.data(), n);
            if (hasContentLength) remainingToRead -= static_cast<uint64_t>(n);
            bytesProcessedFromSock += static_cast<uint64_t>(n);
            return true;
        };

        std::wstring tempDir = getUploadTempDir();
        CreateDirectoryW(tempDir.c_str(), nullptr);

        enum State { EXPECT_BOUNDARY, READ_HEADERS, READ_BODY };
        State state = EXPECT_BOUNDARY;
        bool finishedCleanly = false;

        while (true) {
            if (state == EXPECT_BOUNDARY) {
                while (true) {
                    size_t pos = buf.find(delim);
                    if (pos != std::string::npos) {
                        while (buf.size() < pos + delim.size() + 2) {
                            if (!recvMore()) break;
                        }
                        if (buf.size() >= pos + delim.size() + 2) {
                            if (buf.compare(pos + delim.size(), 2, "--") == 0) {
                                // Closing boundary reached; drain any trailing CRLF
                                while (remainingToRead > 0 && remainingToRead <= 16) {
                                    if (!recvMore()) break;
                                }
                                finishedCleanly = true;
                                return true;
                            }
                            if (buf.compare(pos + delim.size(), 2, "\r\n") == 0) {
                                buf.erase(0, pos + delim.size() + 2);
                                state = READ_HEADERS;
                                break;
                            }
                            if (buf[pos + delim.size()] == '\n') {
                                buf.erase(0, pos + delim.size() + 1);
                                state = READ_HEADERS;
                                break;
                            }
                        }
                        return false;
                    }
                    if (buf.size() > delim.size()) {
                        buf.erase(0, buf.size() - (delim.size() - 1));
                    }
                    if (!recvMore()) {
                        return finishedCleanly;
                    }
                }
            } else if (state == READ_HEADERS) {
                size_t headEnd = std::string::npos;
                while ((headEnd = buf.find("\r\n\r\n")) == std::string::npos) {
                    if (buf.size() > 65536 || !recvMore()) return false;
                }
                std::string partHeaders = buf.substr(0, headEnd);
                buf.erase(0, headEnd + 4);

                MultipartFormData file;
                size_t namePos = partHeaders.find("name=\"");
                if (namePos != std::string::npos) {
                    namePos += 6;
                    size_t nameEnd = partHeaders.find("\"", namePos);
                    if (nameEnd != std::string::npos)
                        file.name = partHeaders.substr(namePos, nameEnd - namePos);
                }
                size_t fnPos = partHeaders.find("filename=\"");
                if (fnPos != std::string::npos) {
                    fnPos += 10;
                    size_t fnEnd = partHeaders.find("\"", fnPos);
                    if (fnEnd != std::string::npos)
                        file.filename = partHeaders.substr(fnPos, fnEnd - fnPos);
                }
                std::string lowerHdrs = detail::toLowerCopy(partHeaders);
                size_t ctPos = lowerHdrs.find("content-type:");
                if (ctPos != std::string::npos) {
                    ctPos += 13;
                    while (ctPos < partHeaders.size() && partHeaders[ctPos] == ' ') ctPos++;
                    size_t ctEnd = partHeaders.find("\r\n", ctPos);
                    if (ctEnd != std::string::npos)
                        file.content_type = partHeaders.substr(ctPos, ctEnd - ctPos);
                    else
                        file.content_type = partHeaders.substr(ctPos);
                }

                HANDLE hFile = INVALID_HANDLE_VALUE;
                bool streamToDisk = !file.filename.empty();
                if (streamToDisk) {
                    uint64_t seq = m_tempFileSeq.fetch_add(1);
                    std::wstring tempPath = tempDir + L"\\wt_up_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(seq) + L".tmp";
                    hFile = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (hFile == INVALID_HANDLE_VALUE) {
                        return false;
                    }
                    file.temp_file_path = tempPath;
                    createdTempFiles.push_back(tempPath);
                }

                auto writeChunk = [&](const char* data, size_t len) -> bool {
                    if (len == 0) return true;
                    file.file_size += static_cast<uint64_t>(len);
                    if (streamToDisk) {
                        size_t writtenTotal = 0;
                        while (writtenTotal < len) {
                            DWORD chunk = static_cast<DWORD>((std::min)(len - writtenTotal, static_cast<size_t>(1024 * 1024)));
                            DWORD written = 0;
                            if (!WriteFile(hFile, data + writtenTotal, chunk, &written, nullptr) || written == 0) {
                                return false;
                            }
                            writtenTotal += static_cast<size_t>(written);
                        }
                    } else {
                        if (file.content.size() + len <= 4 * 1024 * 1024) {
                            file.content.append(data, len);
                        }
                    }
                    return true;
                };

                // READ_BODY loop
                bool partDone = false;
                while (true) {
                    size_t idx = buf.find(searchStr);
                    if (idx != std::string::npos) {
                        if (!writeChunk(buf.data(), idx)) {
                            if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
                            return false;
                        }
                        buf.erase(0, idx + 2); // now buf starts with delim
                        if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);

                        if (!file.name.empty() || !file.filename.empty()) {
                            req.files[file.name] = file;
                            req.file_list.push_back(file);
                        }
                        if (progressCb && req.path == "/upload" && hasContentLength && contentLength > 0) {
                            progressCb(bytesProcessedFromSock, contentLength, file.filename);
                        }
                        partDone = true;
                        state = EXPECT_BOUNDARY;
                        break;
                    }

                    size_t keepTail = searchStr.size() - 1;
                    if (buf.size() > keepTail) {
                        size_t safeBytes = buf.size() - keepTail;
                        if (!writeChunk(buf.data(), safeBytes)) {
                            if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
                            return false;
                        }
                        buf.erase(0, safeBytes);
                    }

                    if (progressCb && req.path == "/upload" && hasContentLength && contentLength > 0) {
                        ULONGLONG now = GetTickCount64();
                        if (now - lastProgressTick >= 100) {
                            lastProgressTick = now;
                            progressCb(bytesProcessedFromSock, contentLength, file.filename);
                        }
                    }

                    if (!recvMore()) {
                        if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
                        return false;
                    }
                }
                if (!partDone) return false;
            }
        }
        return true;
    }

    void handleConnection(SOCKET sock, const std::string& remoteIp, int remotePort) {
        // Set generous per-chunk socket timeouts (60s) for large transfers
        DWORD tv = 60000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

        std::string rawHdr;
        char buf[65536];
        size_t hdrEnd = std::string::npos;

        while (true) {
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            rawHdr.append(buf, n);
            hdrEnd = rawHdr.find("\r\n\r\n");
            if (hdrEnd != std::string::npos) break;
            if (rawHdr.size() > 65536) return;
        }

        if (hdrEnd == std::string::npos) return;

        std::string headerPart = rawHdr.substr(0, hdrEnd);
        std::string bodyBuf = rawHdr.substr(hdrEnd + 4);
        rawHdr.clear();
        rawHdr.shrink_to_fit();

        Request req;
        req.remote_addr = remoteIp;
        req.remote_port = remotePort;

        // Parse Request Line
        std::istringstream stream(headerPart);
        std::string reqLine;
        if (std::getline(stream, reqLine)) {
            if (!reqLine.empty() && reqLine.back() == '\r') reqLine.pop_back();
            std::istringstream lineStream(reqLine);
            lineStream >> req.method >> req.path;
            if (req.path.empty() || req.path == "/index.html") req.path = "/";
        }

        // Query parameters
        size_t qPos = req.path.find('?');
        if (qPos != std::string::npos) {
            std::string qStr = req.path.substr(qPos + 1);
            req.path = req.path.substr(0, qPos);
            std::istringstream qs(qStr);
            std::string pair;
            while (std::getline(qs, pair, '&')) {
                size_t eq = pair.find('=');
                if (eq != std::string::npos)
                    req.params[pair.substr(0, eq)] = pair.substr(eq + 1);
                else
                    req.params[pair] = "";
            }
        }

        // Parse Headers
        std::string hLine;
        while (std::getline(stream, hLine)) {
            if (!hLine.empty() && hLine.back() == '\r') hLine.pop_back();
            size_t cPos = hLine.find(':');
            if (cPos != std::string::npos) {
                std::string k = hLine.substr(0, cPos);
                std::string v = hLine.substr(cPos + 1);
                while (!v.empty() && v.front() == ' ') v.erase(0, 1);
                req.headers[k] = v;
            }
        }

        bool hasContentLength = false;
        uint64_t contentLength = 0;
        std::string contentTypeVal;
        for (const auto& h : req.headers) {
            std::string lk = detail::toLowerCopy(h.first);
            if (lk == "content-length") {
                hasContentLength = true;
                contentLength = std::strtoull(h.second.c_str(), nullptr, 10);
            } else if (lk == "content-type") {
                contentTypeVal = h.second;
            }
        }

        if (hasContentLength && bodyBuf.size() > contentLength) {
            bodyBuf.resize(static_cast<size_t>(contentLength));
        }

        std::string boundary;
        if (detail::toLowerCopy(contentTypeVal).find("multipart/form-data") != std::string::npos) {
            std::string lowerCt = detail::toLowerCopy(contentTypeVal);
            size_t bPos = lowerCt.find("boundary=");
            if (bPos != std::string::npos) {
                boundary = contentTypeVal.substr(bPos + 9);
                size_t semi = boundary.find(';');
                if (semi != std::string::npos) boundary = boundary.substr(0, semi);
                while (!boundary.empty() && (boundary.front() == ' ' || boundary.front() == '"')) boundary.erase(0, 1);
                while (!boundary.empty() && (boundary.back() == ' ' || boundary.back() == '"' || boundary.back() == '\r')) boundary.pop_back();
            }
        }

        std::vector<std::wstring> createdTempFiles;
        bool bodyError = false;
        if (!boundary.empty()) {
            if (!parseMultipartStreaming(sock, bodyBuf, hasContentLength, contentLength, req, boundary, createdTempFiles)) {
                bodyError = true;
            }
        } else if (hasContentLength && contentLength > 0) {
            // Standard non-multipart body (e.g. JSON handshake), capped at 16 MB
            uint64_t cappedLen = (std::min)(contentLength, static_cast<uint64_t>(16 * 1024 * 1024));
            while (bodyBuf.size() < cappedLen) {
                size_t toRead = static_cast<size_t>((std::min)(cappedLen - bodyBuf.size(), static_cast<uint64_t>(sizeof(buf))));
                int n = recv(sock, buf, static_cast<int>(toRead), 0);
                if (n <= 0) break;
                bodyBuf.append(buf, n);
            }
            req.body = std::move(bodyBuf);
        }

        Response res;
        res.headers["Server"] = "WinTray-AirDrop/1.0";
        res.headers["Access-Control-Allow-Origin"] = "*";
        res.headers["Connection"] = "close";

        if (bodyError) {
            for (const auto& tf : createdTempFiles) {
                DeleteFileW(tf.c_str());
            }
            res.status = 400;
            res.set_content("Upload interrupted or malformed", "text/plain");
        } else {
            bool handled = false;
            std::unique_lock<std::mutex> lock(m_mutex);
            if (req.method == "GET") {
                auto it = m_getHandlers.find(req.path);
                if (it != m_getHandlers.end()) {
                    auto fn = it->second;
                    lock.unlock();
                    fn(req, res);
                    handled = true;
                }
            } else if (req.method == "POST") {
                auto it = m_postHandlers.find(req.path);
                if (it != m_postHandlers.end()) {
                    auto fn = it->second;
                    lock.unlock();
                    fn(req, res);
                    handled = true;
                }
            }

            if (!handled) {
                if (lock.owns_lock()) lock.unlock();
                res.status = 404;
                res.set_content("Not Found", "text/plain");
            }
        }

        // Cleanup any unconsumed temp files created for this request
        for (const auto& tf : createdTempFiles) {
            if (GetFileAttributesW(tf.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(tf.c_str());
            }
        }

        std::string statusMsg = (res.status == 200) ? "OK" : (res.status == 204) ? "No Content" : (res.status == 404) ? "Not Found" : "Error";
        std::string headerStr = "HTTP/1.1 " + std::to_string(res.status) + " " + statusMsg + "\r\n";
        for (const auto& h : res.headers) {
            headerStr += h.first + ": " + h.second + "\r\n";
        }
        headerStr += "\r\n";

        if (!detail::sendAll(sock, headerStr.data(), headerStr.size())) {
            return;
        }

        if (!res.stream_file_path.empty()) {
            HANDLE hFile = CreateFileW(res.stream_file_path.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                std::vector<char> fileBuf(262144);
                DWORD bytesRead = 0;
                while (ReadFile(hFile, fileBuf.data(), static_cast<DWORD>(fileBuf.size()), &bytesRead, nullptr) && bytesRead > 0) {
                    if (!detail::sendAll(sock, fileBuf.data(), static_cast<size_t>(bytesRead))) {
                        break;
                    }
                }
                CloseHandle(hFile);
            }
        } else if (!res.body.empty()) {
            detail::sendAll(sock, res.body.data(), res.body.size());
        }
    }
};

struct Result {
    int status = 0;
    std::string body;

    bool operator!() const { return status == 0; }
    explicit operator bool() const { return status != 0; }
};

class Client {
private:
    std::string m_host;
    int m_port = 80;
    int m_connTimeoutSec = 5;
    int m_readTimeoutSec = 60;

public:
    Client(const std::string& host, int port) : m_host(host), m_port(port) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }

    ~Client() {
        WSACleanup();
    }

    void set_connection_timeout(int sec, int = 0) { m_connTimeoutSec = sec; }
    void set_read_timeout(int sec, int = 0) { m_readTimeoutSec = sec; }

    Result Post(const std::string& path, const std::string& body, const char* content_type) {
        std::map<std::string, std::string> headers;
        headers["Content-Type"] = content_type ? content_type : "application/octet-stream";
        return sendRequest("POST", path, headers, body);
    }

    Result PostFilesStream(const std::string& path,
                           const std::vector<MultipartStreamFile>& files,
                           std::function<void(uint64_t sent, uint64_t total)> onProgress = nullptr,
                           std::string* outError = nullptr) {
        Result result;
        if (files.empty()) {
            if (outError) *outError = "No files to send.";
            return result;
        }

        std::string boundary = "----WinTrayBoundary" + std::to_string(GetTickCount64());
        struct PreparedPart {
            std::string header;
            std::wstring filePath;
            uint64_t fileSize = 0;
        };

        std::vector<PreparedPart> parts;
        parts.reserve(files.size());

        uint64_t totalContentLength = 0;
        for (const auto& f : files) {
            HANDLE hTest = CreateFileW(f.file_path.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hTest == INVALID_HANDLE_VALUE) {
                if (outError) *outError = "Cannot open file: " + f.filename;
                return result;
            }
            LARGE_INTEGER fsz = {};
            if (!GetFileSizeEx(hTest, &fsz) || fsz.QuadPart < 0) {
                CloseHandle(hTest);
                if (outError) *outError = "Cannot read file size: " + f.filename;
                return result;
            }
            CloseHandle(hTest);

            PreparedPart p;
            p.filePath = f.file_path;
            p.fileSize = static_cast<uint64_t>(fsz.QuadPart);
            p.header = "--" + boundary + "\r\n";
            p.header += "Content-Disposition: form-data; name=\"" + f.name + "\"";
            if (!f.filename.empty()) p.header += "; filename=\"" + f.filename + "\"";
            p.header += "\r\n";
            if (!f.content_type.empty()) p.header += "Content-Type: " + f.content_type + "\r\n";
            p.header += "\r\n";

            totalContentLength += p.header.size() + p.fileSize + 2; // + "\r\n"
            parts.push_back(std::move(p));
        }

        std::string closingBoundary = "--" + boundary + "--\r\n";
        totalContentLength += closingBoundary.size();

        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) {
            if (outError) *outError = "Socket creation failed.";
            return result;
        }

        DWORD rcvTv = static_cast<DWORD>(m_readTimeoutSec) * 1000;
        DWORD sndTv = 60000; // 60s per chunk send
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTv), sizeof(rcvTv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTv), sizeof(sndTv));

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(m_port));
        inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr);

        if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            closesocket(sock);
            if (outError) *outError = "Connection failed.";
            return result;
        }

        std::string reqHdr = "POST " + path + " HTTP/1.1\r\n";
        reqHdr += "Host: " + m_host + ":" + std::to_string(m_port) + "\r\n";
        reqHdr += "Connection: close\r\n";
        reqHdr += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
        reqHdr += "Content-Length: " + std::to_string(totalContentLength) + "\r\n\r\n";

        if (!detail::sendAll(sock, reqHdr.data(), reqHdr.size())) {
            closesocket(sock);
            if (outError) *outError = "Failed to send HTTP headers.";
            return result;
        }

        std::vector<char> chunkBuf(262144); // 256 KB streaming buffer
        uint64_t totalBytesSent = 0;
        ULONGLONG lastCbTick = 0;

        for (const auto& p : parts) {
            if (!detail::sendAll(sock, p.header.data(), p.header.size())) {
                closesocket(sock);
                if (outError) *outError = "Connection lost while sending header.";
                return result;
            }
            totalBytesSent += p.header.size();

            HANDLE hFile = CreateFileW(p.filePath.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) {
                closesocket(sock);
                if (outError) *outError = "Could not open file during transfer.";
                return result;
            }

            uint64_t remainingFileBytes = p.fileSize;
            while (remainingFileBytes > 0) {
                DWORD toRead = static_cast<DWORD>((std::min)(remainingFileBytes, static_cast<uint64_t>(chunkBuf.size())));
                DWORD bytesRead = 0;
                if (!ReadFile(hFile, chunkBuf.data(), toRead, &bytesRead, nullptr) || bytesRead == 0) {
                    CloseHandle(hFile);
                    closesocket(sock);
                    if (outError) *outError = "Disk read error during streaming.";
                    return result;
                }
                if (!detail::sendAll(sock, chunkBuf.data(), static_cast<size_t>(bytesRead))) {
                    CloseHandle(hFile);
                    closesocket(sock);
                    if (outError) *outError = "Network send failed during transfer.";
                    return result;
                }
                remainingFileBytes -= static_cast<uint64_t>(bytesRead);
                totalBytesSent += static_cast<uint64_t>(bytesRead);

                if (onProgress) {
                    ULONGLONG now = GetTickCount64();
                    if (now - lastCbTick >= 100 || remainingFileBytes == 0) {
                        lastCbTick = now;
                        onProgress(totalBytesSent, totalContentLength);
                    }
                }
            }
            CloseHandle(hFile);

            if (!detail::sendAll(sock, "\r\n", 2)) {
                closesocket(sock);
                if (outError) *outError = "Network send failed between files.";
                return result;
            }
            totalBytesSent += 2;
        }

        if (!detail::sendAll(sock, closingBoundary.data(), closingBoundary.size())) {
            closesocket(sock);
            if (outError) *outError = "Failed to send closing boundary.";
            return result;
        }
        totalBytesSent += closingBoundary.size();
        if (onProgress) onProgress(totalBytesSent, totalContentLength);

        return readResponse(sock);
    }

    Result Get(const std::string& path) {
        std::map<std::string, std::string> headers;
        return sendRequest("GET", path, headers, "");
    }

    Result Get(const std::string& path, const Headers& headers) {
        return sendRequest("GET", path, headers, "");
    }

private:
    Result readResponse(SOCKET sock) {
        Result result;
        std::string rawResp;
        char buf[8192];
        while (true) {
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            rawResp.append(buf, n);
            if (rawResp.size() > 16 * 1024 * 1024) break;
        }
        closesocket(sock);

        size_t hdrEnd = rawResp.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            std::string hdr = rawResp.substr(0, hdrEnd);
            result.body = rawResp.substr(hdrEnd + 4);

            size_t sp1 = hdr.find(' ');
            if (sp1 != std::string::npos) {
                size_t sp2 = hdr.find(' ', sp1 + 1);
                if (sp2 != std::string::npos) {
                    try {
                        result.status = std::stoi(hdr.substr(sp1 + 1, sp2 - sp1 - 1));
                    } catch (...) {
                        result.status = 0;
                    }
                }
            }
        }
        return result;
    }

    Result sendRequest(const std::string& method, const std::string& path,
                       const std::map<std::string, std::string>& headers, const std::string& body) {
        Result result;
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) return result;

        DWORD rcvTv = static_cast<DWORD>(m_readTimeoutSec) * 1000;
        DWORD sndTv = static_cast<DWORD>((std::max)(m_connTimeoutSec, 15)) * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTv), sizeof(rcvTv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTv), sizeof(sndTv));

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(m_port));
        inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr);

        if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            closesocket(sock);
            return result;
        }

        std::string reqHdr = method + " " + path + " HTTP/1.1\r\n";
        reqHdr += "Host: " + m_host + ":" + std::to_string(m_port) + "\r\n";
        reqHdr += "Connection: close\r\n";
        reqHdr += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        for (const auto& h : headers) {
            reqHdr += h.first + ": " + h.second + "\r\n";
        }
        reqHdr += "\r\n";

        if (!detail::sendAll(sock, reqHdr.data(), reqHdr.size())) {
            closesocket(sock);
            return result;
        }
        if (!body.empty() && !detail::sendAll(sock, body.data(), body.size())) {
            closesocket(sock);
            return result;
        }

        return readResponse(sock);
    }
};

} // namespace httplib
