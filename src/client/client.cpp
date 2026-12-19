#include "client/client.hpp"
#include "common/file_utils.hpp"
#include "common/hash_utils.hpp"
#include "network/tcp_client.hpp"
#include <chrono>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace dfs {
namespace client {

static int64_t getFileSize(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return static_cast<int64_t>(st.st_size);
}

Client::Client(const std::vector<std::string>& storageNodes,
               const std::vector<std::string>& metadataNodes)
    : storageNodes_(storageNodes), metadataNodes_(metadataNodes) {
    for (const auto& node : storageNodes) {
        dht_.addNode(node);
    }
}

void Client::uploadFile(const std::string& filepath) {
    auto startTime = std::chrono::steady_clock::now();

    auto chunks = common::splitFileIntoChunks(filepath);
    if (chunks.empty()) {
        std::cerr << "Error: file not found or empty: " << filepath << std::endl;
        return;
    }
    common::hashAllChunks(chunks);

    std::vector<std::string> hashes;
    for (const auto& c : chunks) hashes.push_back(c.hash);
    std::string rootHash = common::computeRootHash(hashes);

    const int replicationFactor = 2;
    auto startChunkUpload = std::chrono::steady_clock::now();
    for (const auto& chunk : chunks) {
        auto nodes = dht_.getNodesForKey(chunk.hash, replicationFactor);
        int successCount = 0;
        for (const auto& nodeAddr : nodes) {
            if (uploadChunkToNode(chunk, nodeAddr)) successCount++;
        }
        if (successCount == 0) {
            std::cerr << "Error: failed to upload chunk " << chunk.index << " to any node" << std::endl;
            return;
        }
    }
    lastChunkUploadDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startChunkUpload).count();

    auto startMetadataUpload = std::chrono::steady_clock::now();
    bool metadataSuccess = false;
    for (const auto& nodeAddr : metadataNodes_) {
        if (putMetadataToNode(nodeAddr, filepath, chunks, rootHash)) {
            metadataSuccess = true;
            break;
        }
    }
    lastMetadataUploadDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startMetadataUpload).count();
    lastTotalUploadDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime).count();

    if (!metadataSuccess) {
        std::cerr << "Error: failed to store metadata — all metadata nodes down?" << std::endl;
    } else {
        int64_t size = getFileSize(filepath);
        std::cout << "  CID:     " << rootHash << std::endl;
        std::cout << "  Chunks:  " << chunks.size() << "  |  Size: " << size << " bytes" << std::endl;
        std::cout << "  Upload complete [" << lastTotalUploadDuration << "ms]" << std::endl;
    }
}

bool Client::putMetadataToNode(const std::string& nodeAddr, const std::string& filepath,
                               const std::vector<common::Chunk>& chunks, const std::string& rootHash) {
    int64_t size = getFileSize(filepath);
    size_t slash = filepath.find_last_of("/\\");
    std::string filename = (slash != std::string::npos) ? filepath.substr(slash + 1) : filepath;
    int chunkSize = common::CHUNK_SIZE;
    int totalChunks = static_cast<int>(chunks.size());
    std::string hashesStr;
    for (size_t i = 0; i < chunks.size(); ++i) {
        if (i > 0) hashesStr += ",";
        hashesStr += chunks[i].hash;
    }
    std::string cmd = "PUT " + filename + " " + std::to_string(size) + " " + std::to_string(chunkSize) +
                      " " + std::to_string(totalChunks) + " " + rootHash + " " + hashesStr;

    std::string addr = nodeAddr;
    for (int attempt = 0; attempt < 4; ++attempt) {
        size_t colon = addr.find(':');
        if (colon == std::string::npos) return false;
        network::TCPClient client;
        if (!client.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) return false;
        if (!client.sendMessage(cmd)) { client.close(); return false; }
        std::string response = client.recvMessage();
        client.close();
        if (response == "ACK") return true;
        if (response.size() >= 9 && response.substr(0, 9) == "REDIRECT ") {
            addr = response.substr(9);  // follow redirect to Raft leader
            continue;
        }
        return false;
    }
    return false;
}

void Client::downloadFile(const std::string& filename, const std::string& outputPath) {
    auto startTime = std::chrono::steady_clock::now();

    common::FileMetadata meta;
    bool found = false;
    for (int i = static_cast<int>(metadataNodes_.size()) - 1; i >= 0; --i) {
        meta = getMetadataFromNode(metadataNodes_[i], filename);
        if (!meta.filename.empty() || !meta.chunkHashes.empty()) {
            found = true;
            break;
        }
    }
    if (!found) {
        std::cerr << "Error: '" << filename << "' not found" << std::endl;
        return;
    }

    std::vector<common::Chunk> chunks;
    for (size_t i = 0; i < meta.chunkHashes.size(); ++i) {
        const std::string& hash = meta.chunkHashes[i];
        auto nodes = dht_.getNodesForKey(hash, 2);
        std::vector<uint8_t> data;
        for (const auto& node : nodes) {
            data = downloadChunkFromNode(hash, node);
            if (!data.empty()) break;
        }
        if (data.empty()) {
            std::cerr << "Error: failed to retrieve chunk " << i << std::endl;
            return;
        }
        common::Chunk c;
        c.index = static_cast<int>(i);
        c.hash = hash;
        c.data = std::move(data);
        c.size = static_cast<int>(c.data.size());
        chunks.push_back(std::move(c));
    }

    lastTotalDownloadDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime).count();

    if (common::reconstructFile(chunks, outputPath)) {
        std::cout << "  Saved to: " << outputPath << std::endl;
        std::cout << "  Download complete [" << lastTotalDownloadDuration << "ms]" << std::endl;
    } else {
        std::cerr << "Error: file reconstruction failed" << std::endl;
    }
}

common::FileMetadata Client::getMetadataFromNode(const std::string& nodeAddr, const std::string& filename) {
    common::FileMetadata meta;
    std::string addr = nodeAddr;
    for (int attempt = 0; attempt < 4; ++attempt) {
        size_t colon = addr.find(':');
        if (colon == std::string::npos) return meta;
        network::TCPClient client;
        if (!client.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) return meta;
        if (!client.sendMessage("GET " + filename)) { client.close(); return meta; }
        std::string response = client.recvMessage();
        client.close();

        if (response.size() > 6 && response.substr(0, 6) == "FOUND ") {
            std::istringstream iss(response.substr(6));
            std::string hashesStr;
            iss >> meta.fileSize >> meta.chunkSize >> meta.totalChunks >> meta.rootHash;
            if (iss >> hashesStr) {
                meta.filename = filename;
                std::istringstream hs(hashesStr);
                std::string h;
                while (std::getline(hs, h, ',')) if (!h.empty()) meta.chunkHashes.push_back(h);
            }
            return meta;
        }
        if (response.size() >= 9 && response.substr(0, 9) == "REDIRECT ") {
            addr = response.substr(9);
            continue;
        }
        return meta;  // NOT_FOUND or error
    }
    return meta;
}

bool Client::uploadChunkToNode(const common::Chunk& chunk, const std::string& nodeAddr) {
    size_t colon = nodeAddr.find(':');
    if (colon == std::string::npos) return false;
    std::string ip = nodeAddr.substr(0, colon);
    int port = std::stoi(nodeAddr.substr(colon + 1));

    network::TCPClient client;
    if (!client.connect(ip, port)) return false;
    if (!client.sendMessage("STORE " + chunk.hash)) {
        client.close();
        return false;
    }
    std::string response = client.recvMessage();
    if (response != "READY") {
        client.close();
        return false;
    }
    if (!client.sendData(chunk.data)) {
        client.close();
        return false;
    }
    response = client.recvMessage();
    client.close();
    return response == "ACK";
}

std::vector<uint8_t> Client::downloadChunkFromNode(const std::string& hash, const std::string& nodeAddr) {
    size_t colon = nodeAddr.find(':');
    if (colon == std::string::npos) return {};
    std::string ip = nodeAddr.substr(0, colon);
    int port = std::stoi(nodeAddr.substr(colon + 1));

    network::TCPClient client;
    if (!client.connect(ip, port)) return {};
    if (!client.sendMessage("GET " + hash)) {
        client.close();
        return {};
    }
    std::string response = client.recvMessage();
    if (response == "FOUND") {
        auto data = client.recvData();
        client.close();
        return data;
    }
    client.close();
    return {};
}

std::vector<common::FileMetadata> Client::listFiles() {
    std::vector<common::FileMetadata> result;

    // Try each known node; follow Raft redirect to find the leader
    for (const auto& startAddr : metadataNodes_) {
        std::string addr = startAddr;
        for (int attempt = 0; attempt < 4; ++attempt) {
            size_t colon = addr.find(':');
            if (colon == std::string::npos) break;
            network::TCPClient client;
            if (!client.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) break;
            if (!client.sendMessage("LIST")) { client.close(); break; }
            std::string response = client.recvMessage();
            client.close();

            if (response == "NO_FILES") return result;
            if (response.size() >= 5 && response.substr(0, 5) == "FILES") {
                std::istringstream iss(response.substr(5));
                std::string line;
                while (std::getline(iss, line)) {
                    if (line.empty()) continue;
                    std::istringstream ls(line);
                    common::FileMetadata meta;
                    ls >> meta.filename >> meta.fileSize >> meta.totalChunks >> meta.rootHash;
                    if (!meta.filename.empty()) result.push_back(meta);
                }
                return result;
            }
            if (response.size() >= 9 && response.substr(0, 9) == "REDIRECT ") {
                addr = response.substr(9);
                continue;
            }
            break;  // REDIRECT_UNKNOWN or error
        }
    }
    return result;
}

bool Client::deleteFile(const std::string& filename) {
    for (const auto& startAddr : metadataNodes_) {
        std::string addr = startAddr;
        for (int attempt = 0; attempt < 4; ++attempt) {
            size_t colon = addr.find(':');
            if (colon == std::string::npos) break;
            network::TCPClient client;
            if (!client.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) break;
            if (!client.sendMessage("DELETE " + filename)) { client.close(); break; }
            std::string response = client.recvMessage();
            client.close();
            if (response == "ACK") return true;
            if (response == "NOT_FOUND") return false;
            if (response.size() >= 9 && response.substr(0, 9) == "REDIRECT ") {
                addr = response.substr(9);
                continue;
            }
            break;
        }
    }
    return false;
}

common::FileMetadata Client::statFile(const std::string& filename) {
    for (int i = static_cast<int>(metadataNodes_.size()) - 1; i >= 0; --i) {
        auto meta = getMetadataFromNode(metadataNodes_[i], filename);
        if (!meta.filename.empty()) return meta;
    }
    return {};
}

void Client::printStatus() const {
    std::cout << "  Storage nodes:" << std::endl;
    for (const auto& addr : storageNodes_) {
        size_t colon = addr.find(':');
        if (colon == std::string::npos) continue;
        std::string ip = addr.substr(0, colon);
        int port = std::stoi(addr.substr(colon + 1));
        network::TCPClient client;
        bool up = client.connect(ip, port) && client.sendMessage("PING") && client.recvMessage() == "PONG";
        client.close();
        std::cout << "    " << addr << "   " << (up ? "UP" : "DOWN") << std::endl;
    }
    std::cout << "  Metadata nodes:" << std::endl;
    for (const auto& addr : metadataNodes_) {
        size_t colon = addr.find(':');
        if (colon == std::string::npos) continue;
        std::string ip = addr.substr(0, colon);
        int port = std::stoi(addr.substr(colon + 1));
        network::TCPClient client;
        std::string role = "DOWN";
        if (client.connect(ip, port) && client.sendMessage("GET_STATUS")) {
            std::string resp = client.recvMessage();
            // resp: "ROLE=HEAD NEXT=9002 PREV=-1"
            auto rolePos = resp.find("ROLE=");
            if (rolePos != std::string::npos) {
                auto spacePos = resp.find(' ', rolePos);
                role = resp.substr(rolePos + 5, spacePos - rolePos - 5);
            }
        }
        client.close();
        std::cout << "    " << addr << "   " << (role == "DOWN" ? "DOWN" : "UP  [" + role + "]") << std::endl;
    }
}

}  // namespace client
}  // namespace dfs
