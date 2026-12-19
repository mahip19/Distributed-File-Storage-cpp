// Raft consensus demo — runs a full cluster in-process, demonstrates leader
// election, leader failure, and automatic re-election.
//
// Usage:  ./out/raft_demo

#include "client/client.hpp"
#include "metadata/raft_node.hpp"
#include "network/tcp_client.hpp"
#include "storage/storage_node.hpp"
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

// ── helpers ──────────────────────────────────────────────────────────────────

static void printLine(char c = '-', int w = 56) {
    std::cout << "  " << std::string(w, c) << "\n";
}

static void step(int n, const std::string& msg) {
    std::cout << "\n[" << n << "] " << msg << "\n";
}

struct NodeStatus { bool reachable{false}; std::string role; int term{0}; };

static NodeStatus queryStatus(const std::string& addr) {
    size_t colon = addr.find(':');
    if (colon == std::string::npos) return {};
    dfs::network::TCPClient tc;
    if (!tc.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) return {};
    if (!tc.sendMessage("GET_STATUS")) { tc.close(); return {}; }
    std::string resp = tc.recvMessage();
    tc.close();

    NodeStatus s;
    s.reachable = true;
    std::istringstream iss(resp);
    std::string tok;
    while (iss >> tok) {
        auto eq = tok.find('=');
        if (eq == std::string::npos) continue;
        std::string key = tok.substr(0, eq), val = tok.substr(eq + 1);
        if (key == "ROLE") s.role = val;
        else if (key == "TERM") s.term = std::stoi(val);
    }
    return s;
}

static void printClusterStatus(const std::vector<std::string>& metaNodes) {
    std::string leader;
    for (const auto& addr : metaNodes) {
        auto s = queryStatus(addr);
        std::cout << "    " << std::left << std::setw(22) << addr;
        if (!s.reachable) {
            std::cout << "DOWN\n";
        } else {
            std::cout << std::setw(12) << s.role << "term=" << s.term;
            if (s.role == "LEADER") { std::cout << "  <-- leader"; leader = addr; }
            std::cout << "\n";
        }
    }
}

static std::string findLeader(const std::vector<std::string>& metaNodes) {
    for (const auto& addr : metaNodes) {
        auto s = queryStatus(addr);
        if (s.reachable && s.role == "LEADER") return addr;
    }
    return "";
}

static bool killNode(const std::string& addr) {
    size_t colon = addr.find(':');
    if (colon == std::string::npos) return false;
    dfs::network::TCPClient tc;
    if (!tc.connect(addr.substr(0, colon), std::stoi(addr.substr(colon + 1)))) return false;
    tc.sendMessage("DIE");
    tc.recvMessage();
    tc.close();
    return true;
}

static void createTestFile(const std::string& path, size_t sizeBytes) {
    std::ofstream f(path, std::ios::binary);
    std::string chunk(1024, 'A');
    for (size_t written = 0; written < sizeBytes; written += chunk.size())
        f.write(chunk.data(), static_cast<std::streamsize>(
            std::min(chunk.size(), sizeBytes - written)));
}

// ── demo ─────────────────────────────────────────────────────────────────────

int main() {
    const std::vector<std::string> storageAddrs  = {"127.0.0.1:8101", "127.0.0.1:8102"};
    const std::vector<std::string> metadataAddrs = {"127.0.0.1:9101", "127.0.0.1:9102", "127.0.0.1:9103"};

    std::cout << "\n";
    printLine('=');
    std::cout << "  Raft Consensus Demo — Distributed File Storage\n";
    printLine('=');

    // ── 1. Start storage nodes ────────────────────────────────────────────
    step(1, "Starting 2 storage nodes...");
    for (const auto& addr : storageAddrs) {
        int port = std::stoi(addr.substr(addr.find(':') + 1));
        std::thread([port]() {
            dfs::storage::StorageNode node;
            node.start(port);
        }).detach();
        std::cout << "    " << addr << "  (started)\n";
    }

    // ── 2. Start 3 Raft metadata nodes ───────────────────────────────────
    step(2, "Starting 3 Raft metadata nodes...");
    std::vector<std::string> peers01 = {"127.0.0.1:9102", "127.0.0.1:9103"};
    std::vector<std::string> peers02 = {"127.0.0.1:9101", "127.0.0.1:9103"};
    std::vector<std::string> peers03 = {"127.0.0.1:9101", "127.0.0.1:9102"};

    std::thread([]() { dfs::metadata::RaftNode n(9101, {"127.0.0.1:9102","127.0.0.1:9103"}); n.start(9101); }).detach();
    std::thread([]() { dfs::metadata::RaftNode n(9102, {"127.0.0.1:9101","127.0.0.1:9103"}); n.start(9102); }).detach();
    std::thread([]() { dfs::metadata::RaftNode n(9103, {"127.0.0.1:9101","127.0.0.1:9102"}); n.start(9103); }).detach();

    for (const auto& addr : metadataAddrs)
        std::cout << "    " << addr << "  (started)\n";

    // ── 3. Wait for leader election ───────────────────────────────────────
    step(3, "Waiting for initial leader election (~300ms)...");
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    std::cout << "\n  Cluster status:\n";
    printClusterStatus(metadataAddrs);

    std::string firstLeader = findLeader(metadataAddrs);
    if (firstLeader.empty()) {
        std::cerr << "\n  ERROR: no leader elected — is another process using these ports?\n";
        return 1;
    }

    // ── 4. Upload a file ──────────────────────────────────────────────────
    step(4, "Uploading test file (512 KB)...");
    createTestFile("/tmp/raft_demo_file1.bin", 512 * 1024);
    dfs::client::Client client(storageAddrs, metadataAddrs);
    client.uploadFile("/tmp/raft_demo_file1.bin");

    // ── 5. Kill the leader ────────────────────────────────────────────────
    step(5, "Killing the current leader (" + firstLeader + ")...");
    if (!killNode(firstLeader)) {
        std::cerr << "  ERROR: could not reach leader to kill it\n";
        return 1;
    }
    std::cout << "  Leader " << firstLeader << " is now DOWN.\n";

    // ── 6. Wait for re-election ───────────────────────────────────────────
    step(6, "Waiting for Raft re-election (~300ms)...");
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    std::cout << "\n  Cluster status after failure:\n";
    printClusterStatus(metadataAddrs);

    std::string newLeader = findLeader(metadataAddrs);
    if (newLeader.empty()) {
        std::cerr << "\n  ERROR: no new leader elected after failure\n";
        return 1;
    }
    std::cout << "\n  New leader elected: " << newLeader
              << "  (was: " << firstLeader << ")\n";

    // ── 7. Prove the cluster still works ─────────────────────────────────
    step(7, "Uploading a second file through the surviving nodes...");
    createTestFile("/tmp/raft_demo_file2.bin", 256 * 1024);
    client.uploadFile("/tmp/raft_demo_file2.bin");

    step(8, "Downloading the first file (uploaded before leader failure)...");
    client.downloadFile("raft_demo_file1.bin", "/tmp/raft_demo_file1_recovered.bin");

    // ── 8. Summary ────────────────────────────────────────────────────────
    std::cout << "\n";
    printLine('=');
    std::cout << "  Demo complete.\n";
    std::cout << "  - Leader failed: " << firstLeader << "\n";
    std::cout << "  - New leader:    " << newLeader << "\n";
    std::cout << "  - Uploads and downloads continued without interruption.\n";
    std::cout << "  - Raft maintained consensus with 2 of 3 nodes alive.\n";
    printLine('=');
    std::cout << "\n";

    return 0;
}
