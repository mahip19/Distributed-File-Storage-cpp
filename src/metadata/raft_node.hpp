#pragma once

#include "common/file_metadata.hpp"
#include "network/tcp_client.hpp"
#include "network/tcp_server.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dfs {
namespace metadata {

struct LogEntry {
    int term{0};
    std::string command;  // "PUT ..." or "DELETE <name>" or "" (no-op)
};

class RaftNode {
public:
    // nodeId should be unique per cluster (we use the port number)
    RaftNode(int nodeId, const std::vector<std::string>& peers);
    void start(int port);

private:
    // ── Server ────────────────────────────────────────────────────────────
    void handleClient(int clientId);

    // ── Raft peer RPCs ────────────────────────────────────────────────────
    void handleRequestVote(int clientId, const std::string& msg);
    void handleAppendEntries(int clientId, const std::string& msg);

    // ── Client-facing operations ──────────────────────────────────────────
    void handlePut(int clientId, const std::string& command);
    void handleGet(int clientId, const std::string& filename);
    void handleList(int clientId);
    void handleDelete(int clientId, const std::string& command);
    void handleDump(int clientId);

    // ── Election & heartbeat ──────────────────────────────────────────────
    void timerLoop();
    void startElection();
    void sendHeartbeats();

    // ── Log replication ───────────────────────────────────────────────────
    // Send AppendEntries to one peer. Pure TCP, no locks held by caller.
    struct AEResult { bool success{false}; int term{0}; int matchIndex{0}; };
    AEResult sendAppendEntries(const std::string& peerAddr,
                                int term, int leaderId,
                                int prevLogIndex, int prevLogTerm,
                                const std::vector<LogEntry>& entries,
                                int leaderCommit);

    // Replicate the entry at entryIndex to a quorum. Returns true on commit.
    bool replicateToQuorum(int entryIndex, int term);

    // ── State machine ─────────────────────────────────────────────────────
    void applyLog();                              // apply log[lastApplied+1..commitIndex]
    void applyCommand(const std::string& cmd);    // apply one PUT/DELETE to metadataStore_

    // ── Helpers ───────────────────────────────────────────────────────────
    int  lastLogIndex() const;   // caller must hold raftMutex_
    int  lastLogTerm()  const;   // caller must hold raftMutex_
    void becomeFollower(int term);               // caller must hold raftMutex_
    void redirectToLeader(int clientId);
    void stepDownIfHigherTerm(int term);         // acquires raftMutex_

    // ── Raft persistent state (would be persisted in a real system) ───────
    int currentTerm_{0};
    int votedFor_{-1};
    std::vector<LogEntry> log_;   // log_[0] is a dummy entry (term=0, cmd="")

    // ── Raft volatile state ───────────────────────────────────────────────
    int commitIndex_{0};
    int lastApplied_{0};

    // ── Leader volatile state ─────────────────────────────────────────────
    std::map<std::string, int> nextIndex_;   // peer addr → next log index to send
    std::map<std::string, int> matchIndex_;  // peer addr → highest log index known replicated

    // ── Role & leader info ────────────────────────────────────────────────
    enum class Role { FOLLOWER, CANDIDATE, LEADER };
    Role role_{Role::FOLLOWER};
    std::string leaderAddr_;  // "ip:port" of current known leader, empty if unknown

    // ── Timers ────────────────────────────────────────────────────────────
    std::chrono::steady_clock::time_point lastHeartbeatReceived_;
    std::chrono::steady_clock::time_point lastHeartbeatSent_;
    int electionTimeoutMs_{200};  // randomized in constructor

    // ── Configuration ─────────────────────────────────────────────────────
    int nodeId_;   // == myPort_
    int myPort_{0};
    std::string myAddr_;  // "127.0.0.1:<port>"
    std::vector<std::string> peers_;

    // ── State machine ─────────────────────────────────────────────────────
    std::map<std::string, common::FileMetadata> metadataStore_;

    // ── Synchronization ───────────────────────────────────────────────────
    std::mutex raftMutex_;   // protects all Raft state above
    std::mutex storeMutex_;  // protects metadataStore_
    std::atomic<bool> running_{false};

    // ── Network ───────────────────────────────────────────────────────────
    network::TCPServer server_;
    std::thread timerThread_;
    std::atomic<int> activeHandlers_{0};
    std::condition_variable handlersCv_;
    std::mutex handlersMutex_;
};

}  // namespace metadata
}  // namespace dfs
