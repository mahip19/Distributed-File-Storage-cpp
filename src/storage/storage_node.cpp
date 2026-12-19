#include "storage/storage_node.hpp"
#include "network/tcp_client.hpp"
#include <iostream>
#include <sstream>
#include <thread>

namespace dfs {
namespace storage {

StorageNode::StorageNode(const std::vector<std::string>& peers)
    : peerNodes_(peers) {}

StorageNode::~StorageNode() {
    running_ = false;
    server_.stop();
}

void StorageNode::start(int port) {
    if (!server_.start(port)) {
        std::cerr << "Failed to start storage node on port " << port << std::endl;
        return;
    }
    running_ = true;
    std::cout << "Storage Node started on port " << port << std::endl;

    // Run anti-entropy sync in the background so the accept loop starts
    // immediately. Running it inline here deadlocks when two storage nodes
    // boot simultaneously: each connects to the other and blocks on the sync
    // reply before either has reached its accept loop.
    // Owned rather than detached: it captures `this` and must finish first.
    syncThread_ = std::thread([this]() { syncWithPeers(); });

    while (running_) {
        int clientId = server_.acceptClient();
        if (clientId != -1) {
            activeHandlers_++;
            std::thread([this, clientId]() {
                handleClient(clientId);
                // Decrement + notify under the mutex so start() cannot observe
                // zero and destroy *this before notify_one() has returned.
                std::lock_guard<std::mutex> lk(handlersMutex_);
                activeHandlers_--;
                handlersCv_.notify_one();
            }).detach();
        }
    }
    // Wait for all client handlers to finish before destroying server
    std::unique_lock<std::mutex> lock(handlersMutex_);
    handlersCv_.wait(lock, [this]() { return activeHandlers_.load() == 0; });
    lock.unlock();
    if (syncThread_.joinable()) syncThread_.join();
}

void StorageNode::handleClient(int clientId) {
    while (running_) {
        std::string command = server_.recvMessage(clientId);
        if (command.empty()) break;

        std::istringstream iss(command);
        std::string op;
        iss >> op;

        if (op == "STORE") {
            std::string hash;
            if (!(iss >> hash)) {
                server_.sendMessage(clientId, "ERROR");
                continue;
            }
            server_.sendMessage(clientId, "READY");
            auto data = server_.recvData(clientId);
            if (!data.empty()) {
                size_t sz = data.size();
                {
                    std::lock_guard<std::mutex> lock(storageMutex_);
                    storage_[hash] = std::move(data);
                }
                server_.sendMessage(clientId, "ACK");
                std::cout << "Stored chunk: " << hash << " (" << sz << " bytes)" << std::endl;
            } else {
                break;
            }
        } else if (op == "GET") {
            std::string hash;
            if (!(iss >> hash)) {
                server_.sendMessage(clientId, "ERROR");
                continue;
            }
            std::vector<uint8_t> data;
            {
                std::lock_guard<std::mutex> lock(storageMutex_);
                auto it = storage_.find(hash);
                if (it != storage_.end()) data = it->second;
            }
            if (!data.empty()) {
                server_.sendMessage(clientId, "FOUND");
                server_.sendData(clientId, data);
                std::cout << "Served chunk: " << hash << std::endl;
            } else {
                server_.sendMessage(clientId, "NOT_FOUND");
            }
        } else if (op == "PING") {
            server_.sendMessage(clientId, "PONG");
        } else if (op == "SYNC_REQUEST") {
            // Respond with all chunk hashes we hold
            std::vector<std::string> hashes;
            {
                std::lock_guard<std::mutex> lock(storageMutex_);
                for (const auto& kv : storage_) hashes.push_back(kv.first);
            }
            if (hashes.empty()) {
                server_.sendMessage(clientId, "CHUNK_LIST_EMPTY");
            } else {
                std::string list;
                for (size_t i = 0; i < hashes.size(); ++i) {
                    if (i > 0) list += ",";
                    list += hashes[i];
                }
                server_.sendMessage(clientId, "CHUNK_LIST " + list);
            }
        } else if (op == "DIE") {
            std::cout << "Received DIE command. Stopping..." << std::endl;
            running_ = false;
            server_.stop();
            break;
        } else {
            server_.sendMessage(clientId, "ERROR");
        }
    }
    server_.closeClient(clientId);
}

void StorageNode::syncWithPeers() {
    if (peerNodes_.empty()) return;
    std::cout << "Syncing with " << peerNodes_.size() << " peer(s)..." << std::endl;

    for (const auto& peerAddr : peerNodes_) {
        if (!running_) break;
        size_t colon = peerAddr.find(':');
        if (colon == std::string::npos) continue;
        std::string ip = peerAddr.substr(0, colon);
        int port = std::stoi(peerAddr.substr(colon + 1));

        // Step 1: request the list of chunk hashes the peer holds
        network::TCPClient reqClient;
        if (!reqClient.connect(ip, port)) {
            std::cout << "  Peer " << peerAddr << " unreachable, skipping." << std::endl;
            continue;
        }
        if (!reqClient.sendMessage("SYNC_REQUEST")) { reqClient.close(); continue; }
        std::string response = reqClient.recvMessage();
        reqClient.close();

        if (response == "CHUNK_LIST_EMPTY") {
            std::cout << "  Peer " << peerAddr << " has no chunks." << std::endl;
            continue;
        }
        if (response.size() < 11 || response.substr(0, 11) != "CHUNK_LIST ") continue;

        // Step 2: fetch each chunk we don't already have
        std::istringstream iss(response.substr(11));
        std::string hashToken;
        int fetched = 0;
        while (std::getline(iss, hashToken, ',')) {
            if (hashToken.empty()) continue;
            {
                std::lock_guard<std::mutex> lock(storageMutex_);
                if (storage_.count(hashToken)) continue;  // already have it
            }
            network::TCPClient getClient;
            if (!getClient.connect(ip, port)) break;
            if (!getClient.sendMessage("GET " + hashToken)) { getClient.close(); continue; }
            std::string resp = getClient.recvMessage();
            if (resp == "FOUND") {
                auto data = getClient.recvData();
                getClient.close();
                if (!data.empty()) {
                    std::lock_guard<std::mutex> lock(storageMutex_);
                    storage_[hashToken] = std::move(data);
                    ++fetched;
                }
            } else {
                getClient.close();
            }
        }
        std::cout << "  Synced " << fetched << " chunk(s) from " << peerAddr << std::endl;
    }
    std::cout << "Sync complete." << std::endl;
}

}  // namespace storage
}  // namespace dfs
