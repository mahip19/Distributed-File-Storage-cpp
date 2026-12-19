#pragma once

#include "common/chunk.hpp"
#include "common/file_metadata.hpp"
#include "dht/consistent_hash.hpp"
#include <string>
#include <vector>

namespace dfs {
namespace client {

class Client {
public:
    Client(const std::vector<std::string>& storageNodes,
           const std::vector<std::string>& metadataNodes);

    void uploadFile(const std::string& filepath);
    void downloadFile(const std::string& filename, const std::string& outputPath);
    std::vector<uint8_t> downloadChunkFromNode(const std::string& hash, const std::string& nodeAddr);

    // Additional commands
    std::vector<common::FileMetadata> listFiles();
    bool deleteFile(const std::string& filename);
    common::FileMetadata statFile(const std::string& filename);
    void printStatus() const;

    // Introspection for the web gateway / visualization layer.
    const std::vector<std::string>& getStorageNodes() const { return storageNodes_; }
    const std::vector<std::string>& getMetadataNodes() const { return metadataNodes_; }
    // Ordered node list (primary first, then replicas) that a chunk hash maps to.
    std::vector<std::string> nodesForChunk(const std::string& hash, int k = 2) const {
        return dht_.getNodesForKey(hash, k);
    }
    // Raw ring position of any key (chunk hash or node address).
    int ringPositionOf(const std::string& key) const { return dht_.keyPosition(key); }
    // Every storage node's position on the consistent-hash ring.
    std::vector<std::pair<int, std::string>> ringLayout() const { return dht_.ringPositions(); }

    long lastMetadataUploadDuration{0};
    long lastChunkUploadDuration{0};
    long lastTotalUploadDuration{0};
    long lastTotalDownloadDuration{0};

private:
    bool putMetadataToNode(const std::string& nodeAddr, const std::string& filepath,
                           const std::vector<common::Chunk>& chunks, const std::string& rootHash);
    common::FileMetadata getMetadataFromNode(const std::string& nodeAddr, const std::string& filename);
    bool uploadChunkToNode(const common::Chunk& chunk, const std::string& nodeAddr);

    dht::ConsistentHash dht_;
    std::vector<std::string> storageNodes_;
    std::vector<std::string> metadataNodes_;
};

}  // namespace client
}  // namespace dfs
