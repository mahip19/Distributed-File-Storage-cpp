#include "metadata/metadata_node.hpp"
#include <chrono>
#include <iostream>
#include <sstream>
#include <thread>

namespace dfs {
namespace metadata {

MetadataNode::MetadataNode(const std::string& nextNodeIp, int nextNodePort,
                           const std::string& prevNodeIp, int prevNodePort,
                           const std::vector<std::string>& allPeers)
    : nextNodeIp_(nextNodeIp), nextNodePort_(nextNodePort),
      prevNodeIp_(prevNodeIp), prevNodePort_(prevNodePort),
      origNextIp_(nextNodeIp), origNextPort_(nextNodePort),
      origPrevIp_(prevNodeIp), origPrevPort_(prevNodePort),
      allPeers_(allPeers) {
    if (nextNodePort == -1 && prevNodePort == -1) {
        role_ = Role::SINGLE;
    } else if (nextNodePort == -1) {
        role_ = Role::TAIL;
    } else if (prevNodePort == -1) {
        role_ = Role::HEAD;
    } else {
        role_ = Role::MIDDLE;
    }
}

void MetadataNode::start(int port) {
    myPort_ = port;
    if (!server_.start(port)) {
        std::cerr << "Failed to start metadata node on port " << port << std::endl;
        return;
    }
    running_ = true;
    std::cout << "Metadata Node started on port " << port << std::endl;

    syncFromPeers();
    rejoinChain();

    // Owned (not detached): it captures `this`, so it must finish before the
    // node is destroyed. A detached thread here caused a use-after-free.
    healthThread_ = std::thread([this]() { healthCheckLoop(); });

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
    std::unique_lock<std::mutex> lock(handlersMutex_);
    handlersCv_.wait(lock, [this]() { return activeHandlers_.load() == 0; });
    lock.unlock();
    if (healthThread_.joinable()) healthThread_.join();
}

void MetadataNode::healthCheckLoop() {
    while (running_) {
        // Sleep 3s in small steps so shutdown isn't delayed by a full period.
        for (int i = 0; i < 30 && running_; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!running_) break;
        if (nextNodePort_ != -1) {
            if (!pingNext()) {
                std::cout << "Port " << myPort_ << ": Next node " << nextNodePort_ << " failed!" << std::endl;
                handleNextNodeFailure();
            }
        }
    }
}

bool MetadataNode::pingNext() {
    dfs::network::TCPClient client;
    if (!client.connect(nextNodeIp_, nextNodePort_)) return false;
    if (!client.sendMessage("PING")) {
        client.close();
        return false;
    }
    std::string resp = client.recvMessage();
    client.close();
    return resp == "PONG";
}

void MetadataNode::handleNextNodeFailure() {
    std::lock_guard<std::mutex> lock(chainMutex_);
    if (skipToPort_ != -1) {
        std::cout << "Port " << myPort_ << ": Recovering using skip node -> " << skipToPort_ << std::endl;
        nextNodeIp_ = skipToIp_;
        nextNodePort_ = skipToPort_;
        skipToIp_.clear();
        skipToPort_ = -1;
        notifyNextOfPredecessor();
    } else {
        std::cout << "Port " << myPort_ << ": No skip node. Becoming TAIL." << std::endl;
        nextNodeIp_.clear();
        nextNodePort_ = -1;
        role_ = (prevNodePort_ == -1) ? Role::SINGLE : Role::TAIL;
    }
}

void MetadataNode::notifyNextOfPredecessor() {
    dfs::network::TCPClient client;
    if (client.connect(nextNodeIp_, nextNodePort_)) {
        client.sendMessage("UPDATE_PREV 127.0.0.1 " + std::to_string(myPort_));
        client.close();
    }
}

void MetadataNode::handleClient(int clientId) {
    while (running_) {
        std::string command = server_.recvMessage(clientId);
        if (command.empty()) break;

        std::istringstream iss(command);
        std::string op;
        iss >> op;

        if (op == "PUT") {
            handlePut(clientId, command);
        } else if (op == "GET") {
            std::string filename;
            if (iss >> filename) handleGet(clientId, filename);
        } else if (op == "LIST") {
            handleList(clientId);
        } else if (op == "DUMP") {
            handleDump(clientId);
        } else if (op == "DELETE") {
            std::string filename;
            if (iss >> filename) handleDelete(clientId, command);
            else server_.sendMessage(clientId, "ERROR");
        } else if (op == "PING") {
            server_.sendMessage(clientId, "PONG");
        } else if (op == "UPDATE_PREV") {
            std::string ip;
            int port;
            if (iss >> ip >> port) {
                std::lock_guard<std::mutex> lock(chainMutex_);
                prevNodeIp_ = ip;
                prevNodePort_ = port;
                if (role_ == Role::HEAD) role_ = Role::MIDDLE;
                if (role_ == Role::SINGLE) role_ = Role::TAIL;
                std::cout << "Port " << myPort_ << ": Updated prev to " << prevNodePort_ << ". New Role: MIDDLE/TAIL" << std::endl;
                server_.sendMessage(clientId, "ACK");
            }
        } else if (op == "UPDATE_NEXT") {
            std::string ip;
            int port;
            if (iss >> ip >> port) {
                std::lock_guard<std::mutex> lock(chainMutex_);
                nextNodeIp_ = ip;
                nextNodePort_ = port;
                if (role_ == Role::TAIL) role_ = Role::MIDDLE;
                if (role_ == Role::SINGLE) role_ = Role::HEAD;
                std::cout << "Port " << myPort_ << ": Updated next to " << nextNodePort_ << std::endl;
                server_.sendMessage(clientId, "ACK");
            }
        } else if (op == "SET_SKIP") {
            std::string ip;
            int port;
            if (iss >> ip >> port) {
                std::lock_guard<std::mutex> lock(chainMutex_);
                skipToIp_ = ip;
                skipToPort_ = port;
                std::cout << "Port " << myPort_ << ": Set skip node to " << skipToPort_ << std::endl;
                server_.sendMessage(clientId, "ACK");
            }
        } else if (op == "GET_STATUS") {
            std::string roleStr = (role_ == Role::HEAD) ? "HEAD" : (role_ == Role::MIDDLE) ? "MIDDLE" : (role_ == Role::TAIL) ? "TAIL" : "SINGLE";
            server_.sendMessage(clientId, "ROLE=" + roleStr + " NEXT=" + std::to_string(nextNodePort_) + " PREV=" + std::to_string(prevNodePort_));
        } else if (op == "DIE") {
            std::cout << "Port " << myPort_ << ": Received DIE command. Stopping..." << std::endl;
            running_ = false;
            server_.stop();
            break;
        } else {
            server_.sendMessage(clientId, "ERROR");
        }
    }
    server_.closeClient(clientId);
}

void MetadataNode::handlePut(int clientId, const std::string& command) {
    std::istringstream iss(command);
    std::string op, filename, rootHash, hashesStr;
    int64_t fileSize;
    int chunkSize, totalChunks;
    if (!(iss >> op >> filename >> fileSize >> chunkSize >> totalChunks >> rootHash >> hashesStr)) {
        server_.sendMessage(clientId, "ERROR_ARGS");
        return;
    }
    common::FileMetadata meta;
    meta.filename = filename;
    meta.fileSize = fileSize;
    meta.chunkSize = chunkSize;
    meta.totalChunks = totalChunks;
    meta.rootHash = rootHash;
    meta.chunkHashes.clear();
    std::string h;
    std::istringstream hs(hashesStr);
    while (std::getline(hs, h, ',')) {
        if (!h.empty()) meta.chunkHashes.push_back(h);
    }

    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        metadataStore_[filename] = meta;
    }
    std::cout << "Port " << myPort_ << ": Stored metadata for " << filename << std::endl;

    bool success = true;
    if (role_ != Role::TAIL && role_ != Role::SINGLE && nextNodePort_ != -1) {
        success = forwardPut(command);
    }

    if (success) {
        server_.sendMessage(clientId, "ACK");
    } else {
        server_.sendMessage(clientId, "ERROR_FORWARD");
    }
}

bool MetadataNode::forwardPut(const std::string& command) {
    dfs::network::TCPClient client;
    if (!client.connect(nextNodeIp_, nextNodePort_)) {
        std::cerr << "Port " << myPort_ << ": Failed to forward to " << nextNodePort_ << std::endl;
        return false;
    }
    if (!client.sendMessage(command)) {
        client.close();
        return false;
    }
    std::string response = client.recvMessage();
    client.close();
    return response == "ACK";
}

void MetadataNode::handleGet(int clientId, const std::string& filename) {
    if (role_ != Role::TAIL && role_ != Role::SINGLE) {
        server_.sendMessage(clientId, "REDIRECT_TO_TAIL");
        return;
    }
    common::FileMetadata meta;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        auto it = metadataStore_.find(filename);
        if (it == metadataStore_.end()) {
            server_.sendMessage(clientId, "NOT_FOUND");
            return;
        }
        meta = it->second;
    }
    std::string hashesStr;
    for (size_t i = 0; i < meta.chunkHashes.size(); ++i) {
        if (i > 0) hashesStr += ",";
        hashesStr += meta.chunkHashes[i];
    }
    std::string msg = "FOUND " + std::to_string(meta.fileSize) + " " + std::to_string(meta.chunkSize) + " " +
                      std::to_string(meta.totalChunks) + " " + meta.rootHash + " " + hashesStr;
    server_.sendMessage(clientId, msg);
}

void MetadataNode::handleDump(int clientId) {
    std::vector<common::FileMetadata> entries;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        for (const auto& kv : metadataStore_) entries.push_back(kv.second);
    }
    if (entries.empty()) {
        server_.sendMessage(clientId, "DUMP_EMPTY");
        return;
    }
    // Format: "DUMP_DATA\n<filename> <fileSize> <chunkSize> <totalChunks> <rootHash> <hashes_csv>\n..."
    std::string response = "DUMP_DATA";
    for (const auto& meta : entries) {
        std::string hashesStr;
        for (size_t i = 0; i < meta.chunkHashes.size(); ++i) {
            if (i > 0) hashesStr += ",";
            hashesStr += meta.chunkHashes[i];
        }
        response += "\n" + meta.filename +
                    " " + std::to_string(meta.fileSize) +
                    " " + std::to_string(meta.chunkSize) +
                    " " + std::to_string(meta.totalChunks) +
                    " " + meta.rootHash +
                    " " + hashesStr;
    }
    server_.sendMessage(clientId, response);
}

void MetadataNode::syncFromPeers() {
    if (allPeers_.empty()) return;
    std::cout << "Port " << myPort_ << ": Syncing metadata from peers..." << std::endl;

    for (const auto& peerAddr : allPeers_) {
        size_t colon = peerAddr.find(':');
        if (colon == std::string::npos) continue;
        std::string ip = peerAddr.substr(0, colon);
        int port = std::stoi(peerAddr.substr(colon + 1));

        dfs::network::TCPClient client;
        if (!client.connect(ip, port)) continue;
        if (!client.sendMessage("DUMP")) { client.close(); continue; }
        std::string response = client.recvMessage();
        client.close();

        if (response == "DUMP_EMPTY") {
            std::cout << "Port " << myPort_ << ": Peer " << peerAddr << " has no metadata." << std::endl;
            return;
        }
        if (response.size() < 9 || response.substr(0, 9) != "DUMP_DATA") continue;

        std::istringstream iss(response.substr(9));
        std::string line;
        int count = 0;
        while (std::getline(iss, line)) {
            if (line.empty()) continue;
            std::istringstream ls(line);
            common::FileMetadata meta;
            std::string hashesStr;
            if (!(ls >> meta.filename >> meta.fileSize >> meta.chunkSize >> meta.totalChunks >> meta.rootHash >> hashesStr))
                continue;
            std::istringstream hs(hashesStr);
            std::string h;
            while (std::getline(hs, h, ',')) {
                if (!h.empty()) meta.chunkHashes.push_back(h);
            }
            {
                std::lock_guard<std::mutex> lock(storeMutex_);
                metadataStore_[meta.filename] = meta;
            }
            ++count;
        }
        std::cout << "Port " << myPort_ << ": Synced " << count << " metadata entries from " << peerAddr << std::endl;
        return;  // one successful sync is enough
    }
    std::cout << "Port " << myPort_ << ": No peers reachable for sync (fresh start or all peers down)." << std::endl;
}

void MetadataNode::rejoinChain() {
    // Step 1: reconnect to original next (making us its new prev)
    if (origNextPort_ != -1) {
        dfs::network::TCPClient client;
        if (client.connect(origNextIp_, origNextPort_)) {
            client.sendMessage("UPDATE_PREV 127.0.0.1 " + std::to_string(myPort_));
            client.recvMessage();  // expect ACK
            client.close();
            nextNodeIp_ = origNextIp_;
            nextNodePort_ = origNextPort_;
            std::cout << "Port " << myPort_ << ": Reconnected to next node " << origNextPort_ << std::endl;
        } else {
            std::cout << "Port " << myPort_ << ": Next node " << origNextPort_ << " unreachable, staying without next." << std::endl;
            nextNodePort_ = -1;
        }
    }

    // Step 2: reconnect to original prev (making us its new next)
    if (origPrevPort_ != -1) {
        dfs::network::TCPClient client;
        if (client.connect(origPrevIp_, origPrevPort_)) {
            client.sendMessage("UPDATE_NEXT 127.0.0.1 " + std::to_string(myPort_));
            client.recvMessage();  // expect ACK
            client.close();
            prevNodeIp_ = origPrevIp_;
            prevNodePort_ = origPrevPort_;
            std::cout << "Port " << myPort_ << ": Reconnected to prev node " << origPrevPort_ << std::endl;
        } else {
            std::cout << "Port " << myPort_ << ": Prev node " << origPrevPort_ << " unreachable, staying without prev." << std::endl;
            prevNodePort_ = -1;
        }
    }

    // Step 3: set role based on what we actually reconnected to
    std::lock_guard<std::mutex> lock(chainMutex_);
    if (prevNodePort_ == -1 && nextNodePort_ == -1) {
        role_ = Role::SINGLE;
    } else if (prevNodePort_ == -1) {
        role_ = Role::HEAD;
    } else if (nextNodePort_ == -1) {
        role_ = Role::TAIL;
    } else {
        role_ = Role::MIDDLE;
    }
    std::string roleStr = (role_ == Role::HEAD) ? "HEAD" : (role_ == Role::MIDDLE) ? "MIDDLE" :
                          (role_ == Role::TAIL) ? "TAIL" : "SINGLE";
    std::cout << "Port " << myPort_ << ": Rejoined chain as " << roleStr << std::endl;
}

void MetadataNode::handleList(int clientId) {
    if (role_ != Role::TAIL && role_ != Role::SINGLE) {
        server_.sendMessage(clientId, "REDIRECT_TO_TAIL");
        return;
    }
    std::vector<common::FileMetadata> entries;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        for (const auto& kv : metadataStore_) {
            entries.push_back(kv.second);
        }
    }
    if (entries.empty()) {
        server_.sendMessage(clientId, "NO_FILES");
        return;
    }
    // Response: "FILES\n<name> <fileSize> <totalChunks> <rootHash>\n..."
    std::string response = "FILES";
    for (const auto& meta : entries) {
        response += "\n" + meta.filename + " " + std::to_string(meta.fileSize) +
                    " " + std::to_string(meta.totalChunks) + " " + meta.rootHash;
    }
    server_.sendMessage(clientId, response);
}

void MetadataNode::handleDelete(int clientId, const std::string& command) {
    std::istringstream iss(command);
    std::string op, filename;
    if (!(iss >> op >> filename)) {
        server_.sendMessage(clientId, "ERROR");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        auto it = metadataStore_.find(filename);
        if (it == metadataStore_.end()) {
            server_.sendMessage(clientId, "NOT_FOUND");
            return;
        }
        metadataStore_.erase(it);
    }
    std::cout << "Port " << myPort_ << ": Deleted metadata for " << filename << std::endl;

    bool success = true;
    if (role_ != Role::TAIL && role_ != Role::SINGLE && nextNodePort_ != -1) {
        success = forwardDelete(command);
    }
    server_.sendMessage(clientId, success ? "ACK" : "ERROR_FORWARD");
}

bool MetadataNode::forwardDelete(const std::string& command) {
    dfs::network::TCPClient client;
    if (!client.connect(nextNodeIp_, nextNodePort_)) return false;
    if (!client.sendMessage(command)) {
        client.close();
        return false;
    }
    std::string response = client.recvMessage();
    client.close();
    return response == "ACK";
}

}  // namespace metadata
}  // namespace dfs
