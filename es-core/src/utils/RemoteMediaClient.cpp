//  SPDX-License-Identifier: MIT
//
//  ES-DE Frontend
//  RemoteMediaClient.cpp
//
//  Optional HTTP media, index, and ROM-cache client for high-latency network libraries.
//

#include "utils/RemoteMediaClient.h"

#include "Log.h"
#include "Settings.h"
#include "utils/FileSystemUtil.h"
#include "utils/StringUtil.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace Utils
{
    namespace
    {
        struct CurlHandle {
            CURL* handle {nullptr};
            CurlHandle()
                : handle {curl_easy_init()}
            {
            }
            ~CurlHandle()
            {
                if (handle != nullptr)
                    curl_easy_cleanup(handle);
            }
        };

        CURL* getThreadCurl()
        {
            thread_local CurlHandle tlsCurl;
            if (tlsCurl.handle == nullptr)
                tlsCurl.handle = curl_easy_init();
            return tlsCurl.handle;
        }

        size_t writeToString(char* ptr, size_t size, size_t nmemb, void* userdata)
        {
            auto* out {static_cast<std::string*>(userdata)};
            out->append(ptr, size * nmemb);
            return size * nmemb;
        }

        size_t writeToVector(char* ptr, size_t size, size_t nmemb, void* userdata)
        {
            auto* out {static_cast<std::vector<unsigned char>*>(userdata)};
            const size_t total {size * nmemb};
            out->insert(out->end(), reinterpret_cast<unsigned char*>(ptr),
                        reinterpret_cast<unsigned char*>(ptr) + total);
            return total;
        }

        size_t writeToFile(char* ptr, size_t size, size_t nmemb, void* userdata)
        {
            auto* out {static_cast<std::ofstream*>(userdata)};
            const size_t total {size * nmemb};
            out->write(ptr, static_cast<std::streamsize>(total));
            return out->good() ? total : 0;
        }

        size_t headerCallback(char* buffer, size_t size, size_t nitems, void* userdata)
        {
            const size_t total {size * nitems};
            auto* headers {static_cast<std::unordered_map<std::string, std::string>*>(userdata)};
            std::string line {buffer, total};
            const size_t colon {line.find(':')};
            if (colon != std::string::npos) {
                std::string key {Utils::String::toLower(Utils::String::trim(line.substr(0, colon)))};
                std::string val {Utils::String::trim(line.substr(colon + 1))};
                (*headers)[std::move(key)] = std::move(val);
            }
            return total;
        }

        std::string toLowerAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        bool isExcludedRomSystem(const std::string& sysName)
        {
            static const std::unordered_set<std::string> excluded {
                "arcade", "mame",    "neogeo",   "cps",          "cps1", "cps2",   "cps3",
                "fbneo",  "naomi",   "naomi2",   "atomiswave",   "model2", "model3",
                "ps3",    "ps3-shortcut", "ps4", "ps5",          "wiiu", "scummvm",
                "dos",    "windows", "windows3x", "windows9x"};
            return excluded.find(toLowerAscii(sysName)) != excluded.cend();
        }

        bool isExcludedRomExtension(const std::string& ext)
        {
            static const std::unordered_set<std::string> excluded {
                ".cue", ".m3u", ".gdi", ".lnk", ".sh", ".bat", ".cmd", ".ps3", ".ps4", ".desktop"};
            return excluded.find(toLowerAscii(ext)) != excluded.cend();
        }

        bool writeFileAtomic(const std::filesystem::path& dest, const char* data, size_t size)
        {
            std::error_code ec;
            std::filesystem::create_directories(dest.parent_path(), ec);
            if (ec)
                return false;

            const auto tid {std::hash<std::thread::id> {}(std::this_thread::get_id())};
            std::filesystem::path tmp {dest};
            tmp += ".tmp." + std::to_string(tid);

            {
                std::ofstream out {tmp, std::ios::binary | std::ios::trunc};
                if (!out.is_open())
                    return false;
                if (size > 0)
                    out.write(data, static_cast<std::streamsize>(size));
                out.close();
                if (!out) {
                    std::filesystem::remove(tmp, ec);
                    return false;
                }
            }

            std::filesystem::rename(tmp, dest, ec);
            if (ec) {
                ec.clear();
                std::filesystem::remove(dest, ec);
                ec.clear();
                std::filesystem::rename(tmp, dest, ec);
                if (ec) {
                    std::filesystem::remove(tmp, ec);
                    return false;
                }
            }
            return true;
        }

        bool readFileToBuffer(const std::filesystem::path& path, RemoteMediaBuffer& out)
        {
            std::ifstream in {path, std::ios::binary | std::ios::ate};
            if (!in.is_open())
                return false;
            const std::streamoff sz {in.tellg()};
            if (sz <= 0)
                return false;
            in.seekg(0, std::ios::beg);
            std::shared_ptr<unsigned char> buf {
                new unsigned char[static_cast<size_t>(sz)],
                [](unsigned char* p) { delete[] p; }};
            in.read(reinterpret_cast<char*>(buf.get()), sz);
            if (!in)
                return false;
            out.ptr = std::move(buf);
            out.length = static_cast<size_t>(sz);
            return true;
        }

        void appendUtf8(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7F) {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FF) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0xFFFF) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0x10FFFF) {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        // Minimal recursive-descent helper specifically for /api/index JSON.
        class JsonCursor
        {
        public:
            explicit JsonCursor(const std::string& src)
                : mSrc {src}
            {
            }

            void skipWs()
            {
                while (mPos < mSrc.size() &&
                       (mSrc[mPos] == ' ' || mSrc[mPos] == '\t' || mSrc[mPos] == '\r' ||
                        mSrc[mPos] == '\n')) {
                    ++mPos;
                }
            }

            bool consume(char c)
            {
                skipWs();
                if (mPos < mSrc.size() && mSrc[mPos] == c) {
                    ++mPos;
                    return true;
                }
                return false;
            }

            bool parseHex4(uint32_t& out)
            {
                if (mPos + 4 > mSrc.size())
                    return false;
                out = 0;
                for (int i {0}; i < 4; ++i) {
                    const char c {mSrc[mPos++]};
                    out <<= 4;
                    if (c >= '0' && c <= '9')
                        out |= static_cast<uint32_t>(c - '0');
                    else if (c >= 'a' && c <= 'f')
                        out |= static_cast<uint32_t>(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F')
                        out |= static_cast<uint32_t>(c - 'A' + 10);
                    else
                        return false;
                }
                return true;
            }

            bool parseString(std::string& out)
            {
                skipWs();
                if (mPos >= mSrc.size() || mSrc[mPos] != '"')
                    return false;
                ++mPos;
                out.clear();
                while (mPos < mSrc.size()) {
                    const char c {mSrc[mPos++]};
                    if (c == '"')
                        return true;
                    if (c == '\\') {
                        if (mPos >= mSrc.size())
                            return false;
                        const char esc {mSrc[mPos++]};
                        switch (esc) {
                            case '"':
                            case '\\':
                            case '/':
                                out.push_back(esc);
                                break;
                            case 'b':
                                out.push_back('\b');
                                break;
                            case 'f':
                                out.push_back('\f');
                                break;
                            case 'n':
                                out.push_back('\n');
                                break;
                            case 'r':
                                out.push_back('\r');
                                break;
                            case 't':
                                out.push_back('\t');
                                break;
                            case 'u': {
                                uint32_t cp {0};
                                if (!parseHex4(cp))
                                    return false;
                                if (cp >= 0xD800 && cp <= 0xDBFF && mPos + 2 <= mSrc.size() &&
                                    mSrc[mPos] == '\\' && mSrc[mPos + 1] == 'u') {
                                    mPos += 2;
                                    uint32_t low {0};
                                    if (!parseHex4(low))
                                        return false;
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                                appendUtf8(out, cp);
                                break;
                            }
                            default:
                                return false;
                        }
                    }
                    else {
                        out.push_back(c);
                    }
                }
                return false;
            }

            bool skipValue()
            {
                skipWs();
                if (mPos >= mSrc.size())
                    return false;
                const char c {mSrc[mPos]};
                if (c == '"') {
                    std::string tmp;
                    return parseString(tmp);
                }
                if (c == '{') {
                    ++mPos;
                    if (consume('}'))
                        return true;
                    while (true) {
                        std::string k;
                        if (!parseString(k) || !consume(':') || !skipValue())
                            return false;
                        if (consume('}'))
                            return true;
                        if (!consume(','))
                            return false;
                    }
                }
                if (c == '[') {
                    ++mPos;
                    if (consume(']'))
                        return true;
                    while (true) {
                        if (!skipValue())
                            return false;
                        if (consume(']'))
                            return true;
                        if (!consume(','))
                            return false;
                    }
                }
                while (mPos < mSrc.size() && mSrc[mPos] != ',' && mSrc[mPos] != '}' &&
                       mSrc[mPos] != ']' && mSrc[mPos] != ' ' && mSrc[mPos] != '\n' &&
                       mSrc[mPos] != '\r' && mSrc[mPos] != '\t') {
                    ++mPos;
                }
                return true;
            }

        private:
            const std::string& mSrc;
            size_t mPos {0};
        };

        std::filesystem::path toFsPath(const std::string& utf8Path)
        {
#if defined(_WIN64)
            return std::filesystem::path {Utils::String::stringToWideString(utf8Path)};
#else
            return std::filesystem::path {utf8Path};
#endif
        }

        uint64_t computeDirSize(const std::filesystem::path& root)
        {
            uint64_t total {0};
            std::error_code ec;
            if (!std::filesystem::exists(root, ec))
                return 0;
            for (const auto& entry :
                 std::filesystem::recursive_directory_iterator(
                     root, std::filesystem::directory_options::skip_permission_denied, ec)) {
                if (entry.is_regular_file(ec)) {
                    const auto sz {entry.file_size(ec)};
                    if (!ec)
                        total += static_cast<uint64_t>(sz);
                }
            }
            return total;
        }
    } // namespace

    RemoteMediaClient& RemoteMediaClient::getInstance()
    {
        static RemoteMediaClient instance;
        return instance;
    }

    std::string RemoteMediaClient::normalizePath(const std::string& path, bool lowerOnWin) const
    {
        std::string out {Utils::FileSystem::getGenericPath(path)};
        std::replace(out.begin(), out.end(), '\\', '/');
        while (out.size() > 1 && out.back() == '/')
            out.pop_back();
#if defined(_WIN64)
        if (lowerOnWin)
            out = Utils::String::toLower(out);
#else
        (void)lowerOnWin;
#endif
        return out;
    }

    std::string RemoteMediaClient::urlEncodePath(const std::string& relPath)
    {
        static const char hex[] = "0123456789ABCDEF";
        std::string out;
        out.reserve(relPath.size() * 2);
        for (unsigned char c : relPath) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
                out.push_back(static_cast<char>(c));
            }
            else {
                out.push_back('%');
                out.push_back(hex[(c >> 4) & 0xF]);
                out.push_back(hex[c & 0xF]);
            }
        }
        return out;
    }

    void RemoteMediaClient::init(const std::string& mediaDirectory, const std::string& romDirectory)
    {
        mActive.store(false, std::memory_order_release);

        std::string baseUrl {
            Utils::String::trim(Settings::getInstance()->getString("RemoteMediaURL"))};
        if (baseUrl.empty())
            return;

        while (!baseUrl.empty() && baseUrl.back() == '/')
            baseUrl.pop_back();

        mBaseUrl = baseUrl;
        mMediaDirectoryRaw = Utils::FileSystem::getGenericPath(mediaDirectory);
        if (!mMediaDirectoryRaw.empty() && mMediaDirectoryRaw.back() != '/')
            mMediaDirectoryRaw.push_back('/');
        mMediaDirectoryNorm = normalizePath(mMediaDirectoryRaw, true);

        mRomDirectoryRaw = Utils::FileSystem::getGenericPath(romDirectory);
        if (!mRomDirectoryRaw.empty() && mRomDirectoryRaw.back() != '/')
            mRomDirectoryRaw.push_back('/');
        mRomDirectoryNorm = normalizePath(mRomDirectoryRaw, true);

        mMediaCacheDir = Settings::getInstance()->getString("RemoteMediaCacheDir");
        if (mMediaCacheDir.empty())
            mMediaCacheDir = Utils::FileSystem::getAppDataDirectory() + "/remote_media_cache";
        mMediaCacheDir = normalizePath(mMediaCacheDir, false);

        mRomCacheDir = Settings::getInstance()->getString("RemoteRomCacheDir");
        if (!mRomCacheDir.empty())
            mRomCacheDir = normalizePath(mRomCacheDir, false);

        const int mediaMaxMB {std::max(64, Settings::getInstance()->getInt("RemoteMediaCacheMaxMB"))};
        const int romMaxMB {std::max(128, Settings::getInstance()->getInt("RemoteRomCacheMaxMB"))};
        const int romMaxFileMB {
            std::max(1, Settings::getInstance()->getInt("RemoteRomCacheMaxFileMB"))};
        mMediaCacheMaxBytes = static_cast<uint64_t>(mediaMaxMB) * 1024ULL * 1024ULL;
        mRomCacheMaxBytes = static_cast<uint64_t>(romMaxMB) * 1024ULL * 1024ULL;
        mRomCacheMaxFileBytes = static_cast<uint64_t>(romMaxFileMB) * 1024ULL * 1024ULL;
        mLatencyThresholdMs =
            std::max(1, Settings::getInstance()->getInt("RemoteMediaLatencyThresholdMs"));

        const std::filesystem::path indexPath {toFsPath(mMediaCacheDir + "/index.json")};
        const std::filesystem::path etagPath {toFsPath(mMediaCacheDir + "/index.etag")};

        std::string cachedEtag;
        {
            std::ifstream ef {etagPath};
            if (ef.is_open())
                std::getline(ef, cachedEtag);
            cachedEtag = Utils::String::trim(cachedEtag);
        }

        const bool haveCachedIndex {std::filesystem::exists(indexPath)};

        std::string responseBody;
        std::unordered_map<std::string, std::string> respHeaders;
        long httpCode {0};
        long rttMs {-1};
        CURLcode rc {CURLE_FAILED_INIT};

        CURL* curl {getThreadCurl()};
        if (curl != nullptr) {
            curl_easy_reset(curl);
            const std::string indexUrl {mBaseUrl + "/api/index"};
            curl_easy_setopt(curl, CURLOPT_URL, indexUrl.c_str());
            curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToString);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBody);
            curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
            curl_easy_setopt(curl, CURLOPT_HEADERDATA, &respHeaders);

            struct curl_slist* hdrs {nullptr};
            if (haveCachedIndex && !cachedEtag.empty()) {
                const std::string inm {"If-None-Match: " + cachedEtag};
                hdrs = curl_slist_append(hdrs, inm.c_str());
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
            }

            rc = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
            curl_off_t startXferUs {0};
            curl_off_t connectUs {0};
            curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME_T, &startXferUs);
            curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME_T, &connectUs);
            if (connectUs > 0)
                rttMs = static_cast<long>(connectUs / 1000);
            else if (startXferUs > 0)
                rttMs = static_cast<long>(startXferUs / 1000);

            if (hdrs != nullptr)
                curl_slist_free_all(hdrs);
        }

        std::string indexJson;
        if (rc == CURLE_OK && httpCode == 200 && !responseBody.empty()) {
            indexJson = std::move(responseBody);
            writeFileAtomic(indexPath, indexJson.data(), indexJson.size());
            auto eit = respHeaders.find("etag");
            if (eit != respHeaders.end() && !eit->second.empty())
                writeFileAtomic(etagPath, eit->second.data(), eit->second.size());
        }
        else if (haveCachedIndex && (httpCode == 304 || rc != CURLE_OK)) {
            std::ifstream in {indexPath, std::ios::binary};
            if (in.is_open()) {
                std::ostringstream ss;
                ss << in.rdbuf();
                indexJson = ss.str();
            }
            if (rc != CURLE_OK) {
                LOG(LogWarning) << "RemoteMediaClient: Server unreachable ("
                                << curl_easy_strerror(rc) << "), using cached index";
            }
        }
        else {
            LOG(LogWarning) << "RemoteMediaClient: Failed to fetch /api/index (curl=" << rc
                            << ", http=" << httpCode << "), disabling remote client";
            return;
        }

        if (indexJson.empty() || !parseIndexJson(indexJson)) {
            LOG(LogError) << "RemoteMediaClient: Failed to parse media index JSON";
            return;
        }

        const bool highLatency {rttMs < 0 ? true : (rttMs > mLatencyThresholdMs)};
        mLatencyMs.store(rttMs, std::memory_order_release);
        mHighLatency.store(highLatency, std::memory_order_release);
        mActive.store(true, std::memory_order_release);

        mApproxMediaCacheBytes.store(computeDirSize(toFsPath(mMediaCacheDir)),
                                     std::memory_order_relaxed);
        if (!mRomCacheDir.empty()) {
            mApproxRomCacheBytes.store(computeDirSize(toFsPath(mRomCacheDir)),
                                       std::memory_order_relaxed);
        }

        LOG(LogInfo) << "RemoteMediaClient active: url=" << mBaseUrl << " rtt=" << rttMs
                     << "ms mode=" << (highLatency ? "VPN/high-latency" : "LAN")
                     << " http=" << httpCode << " rom_systems=" << mRomSystems.size()
                     << " media_files=" << mMediaPathMap.size();
    }

    bool RemoteMediaClient::parseIndexJson(const std::string& json)
    {
        std::unordered_set<std::string> romSystems;
        std::unordered_map<std::string, std::unordered_map<std::string, std::string>> mediaIndex;
        std::unordered_map<std::string, std::string> mediaPathMap;

        JsonCursor cur {json};
        if (!cur.consume('{'))
            return false;

        if (!cur.consume('}')) {
            while (true) {
                std::string topKey;
                if (!cur.parseString(topKey) || !cur.consume(':'))
                    return false;

                if (topKey == "rom_systems") {
                    if (!cur.consume('['))
                        return false;
                    if (!cur.consume(']')) {
                        while (true) {
                            std::string sys;
                            if (!cur.parseString(sys))
                                return false;
#if defined(_WIN64)
                            romSystems.emplace(Utils::String::toLower(sys));
#else
                            romSystems.emplace(sys);
#endif
                            if (cur.consume(']'))
                                break;
                            if (!cur.consume(','))
                                return false;
                        }
                    }
                }
                else if (topKey == "media") {
                    if (!cur.consume('{'))
                        return false;
                    if (!cur.consume('}')) {
                        while (true) {
                            std::string sysName;
                            if (!cur.parseString(sysName) || !cur.consume(':') || !cur.consume('{'))
                                return false;
                            if (!cur.consume('}')) {
                                while (true) {
                                    std::string subdir;
                                    if (!cur.parseString(subdir) || !cur.consume(':') ||
                                        !cur.consume('{')) {
                                        return false;
                                    }
                                    const std::string bucketKey {
                                        toLowerAscii(sysName + "/" + subdir)};
                                    auto& bucket {mediaIndex[bucketKey]};
                                    if (!cur.consume('}')) {
                                        while (true) {
                                            std::string stemLower;
                                            std::string relPath;
                                            if (!cur.parseString(stemLower) || !cur.consume(':') ||
                                                !cur.parseString(relPath)) {
                                                return false;
                                            }
                                            bucket.emplace(toLowerAscii(stemLower), relPath);
                                            mediaPathMap.emplace(toLowerAscii(relPath), relPath);
                                            if (cur.consume('}'))
                                                break;
                                            if (!cur.consume(','))
                                                return false;
                                        }
                                    }
                                    if (cur.consume('}'))
                                        break;
                                    if (!cur.consume(','))
                                        return false;
                                }
                            }
                            if (cur.consume('}'))
                                break;
                            if (!cur.consume(','))
                                return false;
                        }
                    }
                }
                else {
                    if (!cur.skipValue())
                        return false;
                }

                if (cur.consume('}'))
                    break;
                if (!cur.consume(','))
                    return false;
            }
        }

        std::lock_guard<std::mutex> lock {mIndexMutex};
        mRomSystems = std::move(romSystems);
        mMediaIndex = std::move(mediaIndex);
        mMediaPathMap = std::move(mediaPathMap);
        return true;
    }

    bool RemoteMediaClient::hasRomSystem(const std::string& systemDirName) const
    {
        if (!isActive())
            return false;
#if defined(_WIN64)
        const std::string key {Utils::String::toLower(systemDirName)};
#else
        const std::string& key {systemDirName};
#endif
        std::lock_guard<std::mutex> lock {mIndexMutex};
        return mRomSystems.find(key) != mRomSystems.cend();
    }

    bool RemoteMediaClient::extractMediaRelPath(const std::string& fullPath,
                                                std::string& outRelPath) const
    {
        if (!isActive() || mMediaDirectoryNorm.empty())
            return false;
        const std::string normFull {normalizePath(fullPath, false)};
        if (normFull.size() <= mMediaDirectoryNorm.size() + 1)
            return false;
        const std::string prefixCheck {normalizePath(fullPath, true)};
        if (!Utils::String::startsWith(prefixCheck, mMediaDirectoryNorm + "/"))
            return false;
        outRelPath = normFull.substr(mMediaDirectoryNorm.size() + 1);
        return !outRelPath.empty();
    }

    bool RemoteMediaClient::hasMedia(const std::string& relPath) const
    {
        if (!isActive())
            return false;
        const std::string key {toLowerAscii(relPath)};
        std::lock_guard<std::mutex> lock {mIndexMutex};
        return mMediaPathMap.find(key) != mMediaPathMap.cend();
    }

    std::string RemoteMediaClient::findMedia(const std::string& systemName,
                                             const std::string& subdirectory,
                                             const std::string& subFolders,
                                             const std::string& displayName) const
    {
        if (!isActive())
            return "";

        std::string sub {Utils::FileSystem::getGenericPath(subFolders)};
        std::replace(sub.begin(), sub.end(), '\\', '/');
        while (!sub.empty() && sub.front() == '/')
            sub.erase(sub.begin());
        while (!sub.empty() && sub.back() == '/')
            sub.pop_back();

        const std::string bucketKey {toLowerAscii(systemName + "/" + subdirectory)};
        const std::string itemKey {
            toLowerAscii(sub.empty() ? displayName : (sub + "/" + displayName))};

        std::lock_guard<std::mutex> lock {mIndexMutex};
        auto bit = mMediaIndex.find(bucketKey);
        if (bit == mMediaIndex.cend())
            return "";
        auto fit = bit->second.find(itemKey);
        if (fit == bit->second.cend())
            return "";
        return mMediaDirectoryRaw + fit->second;
    }

    std::string RemoteMediaClient::buildMediaUrl(const std::string& relPath, bool vpnProfile) const
    {
        return mBaseUrl + "/media/" + urlEncodePath(relPath) +
               (vpnProfile ? "?profile=vpn" : "?profile=lan");
    }

    RemoteMediaBuffer RemoteMediaClient::getMediaBytes(const std::string& relPath)
    {
        RemoteMediaBuffer result;
        if (!isActive())
            return result;

        std::string canonicalRel {relPath};
        {
            std::lock_guard<std::mutex> lock {mIndexMutex};
            auto it = mMediaPathMap.find(toLowerAscii(relPath));
            if (it == mMediaPathMap.cend())
                return result;
            canonicalRel = it->second;
        }

        const bool vpn {mHighLatency.load(std::memory_order_acquire)};
        const std::filesystem::path lanCachePath {toFsPath(mMediaCacheDir + "/lan/" + canonicalRel)};
        const std::filesystem::path vpnCachePath {toFsPath(mMediaCacheDir + "/vpn/" + canonicalRel)};

        // Always prefer an already-cached LAN full-res copy if present locally on SSD.
        if (readFileToBuffer(lanCachePath, result))
            return result;
        if (vpn && readFileToBuffer(vpnCachePath, result))
            return result;

        const std::string url {buildMediaUrl(canonicalRel, vpn)};
        std::vector<unsigned char> body;
        long httpCode {0};
        CURLcode rc {CURLE_FAILED_INIT};

        CURL* curl {getThreadCurl()};
        if (curl != nullptr) {
            curl_easy_reset(curl);
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToVector);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
            rc = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        }

        if (rc != CURLE_OK || httpCode != 200 || body.empty())
            return result;

        const std::filesystem::path& dest {vpn ? vpnCachePath : lanCachePath};
        if (writeFileAtomic(dest, reinterpret_cast<const char*>(body.data()), body.size())) {
            mApproxMediaCacheBytes.fetch_add(body.size(), std::memory_order_relaxed);
            maybeEvictMediaCache();
        }

        std::shared_ptr<unsigned char> buf {
            new unsigned char[body.size()], [](unsigned char* p) { delete[] p; }};
        std::copy(body.begin(), body.end(), buf.get());
        result.ptr = std::move(buf);
        result.length = body.size();
        return result;
    }

    std::string RemoteMediaClient::prepareLocalRom(const std::string& systemName,
                                                   const std::string& originalRomPath)
    {
        if (!isActive() || !isHighLatency() || mRomCacheDir.empty())
            return originalRomPath;

        if (isExcludedRomSystem(systemName))
            return originalRomPath;

        const std::string ext {Utils::FileSystem::getExtension(originalRomPath)};
        if (isExcludedRomExtension(ext))
            return originalRomPath;

        const std::string normFull {normalizePath(originalRomPath, false)};
        const std::string normCheck {normalizePath(originalRomPath, true)};
        if (!Utils::String::startsWith(normCheck, mRomDirectoryNorm + "/"))
            return originalRomPath;

        const std::string relPath {normFull.substr(mRomDirectoryNorm.size() + 1)};
        if (relPath.empty())
            return originalRomPath;

        const std::string url {mBaseUrl + "/roms/" + urlEncodePath(relPath)};
        std::unordered_map<std::string, std::string> headers;
        long httpCode {0};
        curl_off_t contentLen {-1};
        CURLcode rc {CURLE_FAILED_INIT};

        CURL* curl {getThreadCurl()};
        if (curl == nullptr)
            return originalRomPath;

        curl_easy_reset(curl);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
        rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &contentLen);

        if (rc != CURLE_OK || httpCode != 200 || contentLen <= 0 ||
            static_cast<uint64_t>(contentLen) > mRomCacheMaxFileBytes) {
            return originalRomPath;
        }

        const std::string etag {headers["etag"]};
        const std::string lastMod {headers["last-modified"]};
        const std::string expectedMeta {std::to_string(contentLen) + "|" + etag + "|" + lastMod};

        const std::string localPathStr {mRomCacheDir + "/" + relPath};
        const std::filesystem::path localPath {toFsPath(localPathStr)};
        const std::filesystem::path metaPath {toFsPath(localPathStr + ".meta")};

        std::error_code ec;
        if (std::filesystem::is_regular_file(localPath, ec) &&
            std::filesystem::is_regular_file(metaPath, ec)) {
            std::ifstream mf {metaPath};
            std::string existingMeta;
            std::getline(mf, existingMeta);
            if (existingMeta == expectedMeta &&
                static_cast<curl_off_t>(std::filesystem::file_size(localPath, ec)) == contentLen) {
                LOG(LogInfo) << "RemoteMediaClient: ROM cache hit \"" << relPath << "\"";
                return localPathStr;
            }
        }

        std::filesystem::create_directories(localPath.parent_path(), ec);
        std::filesystem::path tmpPath {localPath};
        tmpPath += ".tmp";

        LOG(LogInfo) << "RemoteMediaClient: Caching ROM \"" << relPath << "\" ("
                     << (contentLen / 1024) << " KB) over HTTP...";

        {
            std::ofstream out {tmpPath, std::ios::binary | std::ios::trunc};
            if (!out.is_open())
                return originalRomPath;

            curl_easy_reset(curl);
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToFile);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
            rc = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
            out.close();
        }

        if (rc != CURLE_OK || httpCode != 200 ||
            static_cast<curl_off_t>(std::filesystem::file_size(tmpPath, ec)) != contentLen) {
            LOG(LogWarning) << "RemoteMediaClient: Failed to cache ROM \"" << relPath
                            << "\" (curl=" << rc << ", http=" << httpCode << ")";
            std::filesystem::remove(tmpPath, ec);
            return originalRomPath;
        }

        std::filesystem::rename(tmpPath, localPath, ec);
        if (ec) {
            ec.clear();
            std::filesystem::remove(localPath, ec);
            ec.clear();
            std::filesystem::rename(tmpPath, localPath, ec);
            if (ec) {
                std::filesystem::remove(tmpPath, ec);
                return originalRomPath;
            }
        }
        writeFileAtomic(metaPath, expectedMeta.data(), expectedMeta.size());
        mApproxRomCacheBytes.fetch_add(static_cast<uint64_t>(contentLen), std::memory_order_relaxed);
        maybeEvictRomCache();
        return localPathStr;
    }

    void RemoteMediaClient::updateCacheFileBytes(const std::string& cacheRoot,
                                                 uint64_t maxBytes,
                                                 std::atomic<uint64_t>& approxBytes,
                                                 std::atomic<bool>& evictingFlag)
    {
        if (approxBytes.load(std::memory_order_relaxed) <= maxBytes)
            return;
        bool expected {false};
        if (!evictingFlag.compare_exchange_strong(expected, true))
            return;

        std::thread([cacheRoot, maxBytes, &approxBytes, &evictingFlag]() {
            struct Entry {
                std::filesystem::path path;
                uint64_t size;
                std::filesystem::file_time_type mtime;
            };
            std::vector<Entry> entries;
            uint64_t total {0};
            std::error_code ec;
            const std::filesystem::path root {toFsPath(cacheRoot)};
            for (const auto& de : std::filesystem::recursive_directory_iterator(
                     root, std::filesystem::directory_options::skip_permission_denied, ec)) {
                if (!de.is_regular_file(ec))
                    continue;
#if defined(_WIN64)
                const std::string fn {
                    Utils::String::wideStringToString(de.path().filename().wstring())};
#else
                const std::string fn {de.path().filename().string()};
#endif
                if (fn == "index.json" || fn == "index.etag")
                    continue;
                const auto sz {static_cast<uint64_t>(de.file_size(ec))};
                const auto mt {de.last_write_time(ec)};
                if (!ec) {
                    entries.push_back({de.path(), sz, mt});
                    total += sz;
                }
            }
            const uint64_t target {(maxBytes * 85ULL) / 100ULL};
            if (total > maxBytes) {
                std::sort(entries.begin(), entries.end(),
                          [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
                for (const auto& e : entries) {
                    if (total <= target)
                        break;
                    std::filesystem::remove(e.path, ec);
                    if (!ec)
                        total -= e.size;
                }
            }
            approxBytes.store(total, std::memory_order_relaxed);
            evictingFlag.store(false, std::memory_order_release);
        }).detach();
    }

    void RemoteMediaClient::maybeEvictMediaCache()
    {
        updateCacheFileBytes(mMediaCacheDir, mMediaCacheMaxBytes, mApproxMediaCacheBytes,
                             mEvictingMedia);
    }

    void RemoteMediaClient::maybeEvictRomCache()
    {
        if (!mRomCacheDir.empty()) {
            updateCacheFileBytes(mRomCacheDir, mRomCacheMaxBytes, mApproxRomCacheBytes,
                                 mEvictingRom);
        }
    }

} // namespace Utils
