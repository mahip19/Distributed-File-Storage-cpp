#pragma once

#include "network/tcp_server.hpp"
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dfs {
namespace storage {

class StorageNode {
public:
    explicit StorageNode(const std::vector<std::string>& peers = {});
    ~StorageNode();
    void start(int port);

private:
    void handleClient(int clientId);
    void syncWithPeers();

    dfs::network::TCPServer server_;
    std::map<std::string, std::vector<uint8_t>> storage_;
    std::vector<std::string> peerNodes_;
    std::mutex storageMutex_;
    std::atomic<bool> running_{false};
    std::atomic<int> activeHandlers_{0};
    std::condition_variable handlersCv_;
    std::mutex handlersMutex_;
    std::thread syncThread_;  // joined before start() returns
};

}  // namespace storage
}  // namespace dfs
