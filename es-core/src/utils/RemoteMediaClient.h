//  SPDX-License-Identifier: MIT
//
//  ES-DE Frontend
//  RemoteMediaClient.h
//
//  Optional HTTP media, index, and ROM-cache client for high-latency network libraries.
//

#ifndef ES_CORE_UTILS_REMOTE_MEDIA_CLIENT_H
#define ES_CORE_UTILS_REMOTE_MEDIA_CLIENT_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace Utils
{
    struct RemoteMediaBuffer {
        std::shared_ptr<unsigned char> ptr;
        size_t length {0};
    };

    class RemoteMediaClient
    {
    public:
        static RemoteMediaClient& getInstance();

        // Loads settings, refreshes /api/index (with ETag/gzip), measures RTT, and activates
        // the client when RemoteMediaURL is configured and an index is available.
        void init(const std::string& mediaDirectory, const std::string& romDirectory);

        bool isActive() const { return mActive.load(std::memory_order_acquire); }
        bool isHighLatency() const { return mHighLatency.load(std::memory_order_acquire); }
        long getLatencyMs() const { return mLatencyMs.load(std::memory_order_acquire); }

        const std::unordered_set<std::string>& getRomSystems() const { return mRomSystems; }
        bool hasRomSystem(const std::string& systemDirName) const;

        // Returns true if fullPath is inside the configured MediaDirectory and extracts its
        // normalized forward-slash relative path (no leading slash).
        bool extractMediaRelPath(const std::string& fullPath, std::string& outRelPath) const;

        // O(1) lookup against the in-memory media index.
        bool hasMedia(const std::string& relPath) const;
        std::string findMedia(const std::string& systemName,
                              const std::string& subdirectory,
                              const std::string& subFolders,
                              const std::string& displayName) const;

        // Builds an HTTP URL for a relative media path.
        std::string buildMediaUrl(const std::string& relPath, bool vpnProfile) const;

        // Fetches media bytes from local SSD cache or HTTP server (with keep-alive and atomic
        // SSD write). Returns {nullptr, 0} on failure.
        RemoteMediaBuffer getMediaBytes(const std::string& relPath);

        // Downloads a single-file ROM to RemoteRomCacheDir on high-latency links when eligible.
        // Returns originalRomPath unchanged when disabled, ineligible, or on error.
        std::string prepareLocalRom(const std::string& systemName,
                                    const std::string& originalRomPath);

        static std::string urlEncodePath(const std::string& relPath);

    private:
        RemoteMediaClient() = default;
        ~RemoteMediaClient() = default;

        bool parseIndexJson(const std::string& json);
        void maybeEvictMediaCache();
        void maybeEvictRomCache();
        void updateCacheFileBytes(const std::string& cacheRoot,
                                  uint64_t maxBytes,
                                  std::atomic<uint64_t>& approxBytes,
                                  std::atomic<bool>& evictingFlag);
        std::string normalizePath(const std::string& path, bool lowerOnWin) const;

        std::atomic<bool> mActive {false};
        std::atomic<bool> mHighLatency {false};
        std::atomic<long> mLatencyMs {-1};

        std::string mBaseUrl;
        std::string mMediaDirectoryRaw;
        std::string mMediaDirectoryNorm;
        std::string mRomDirectoryRaw;
        std::string mRomDirectoryNorm;
        std::string mMediaCacheDir;
        std::string mRomCacheDir;
        uint64_t mMediaCacheMaxBytes {8192ULL * 1024ULL * 1024ULL};
        uint64_t mRomCacheMaxBytes {16384ULL * 1024ULL * 1024ULL};
        uint64_t mRomCacheMaxFileBytes {256ULL * 1024ULL * 1024ULL};
        long mLatencyThresholdMs {25};

        std::unordered_set<std::string> mRomSystems;
        // Key: lower(system + "/" + subdir) -> (lower(subpath_stem) -> relPath)
        std::unordered_map<std::string, std::unordered_map<std::string, std::string>> mMediaIndex;
        // Key: lower(relPath) -> canonical relPath
        std::unordered_map<std::string, std::string> mMediaPathMap;

        std::atomic<uint64_t> mApproxMediaCacheBytes {0};
        std::atomic<uint64_t> mApproxRomCacheBytes {0};
        std::atomic<bool> mEvictingMedia {false};
        std::atomic<bool> mEvictingRom {false};
        mutable std::mutex mIndexMutex;
    };

} // namespace Utils

#endif // ES_CORE_UTILS_REMOTE_MEDIA_CLIENT_H
