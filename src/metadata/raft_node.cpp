#include "metadata/raft_node.hpp"
#include <chrono>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>

namespace dfs {
namespace metadata {

// ── Construction ─────────────────────────────────────────────────────────────

RaftNode::RaftNode(int nodeId, const std::vector<std::string>& peers)
    : nodeId_(nodeId), peers_(peers) {
    log_.push_back({0, ""});  // dummy entry at index 0
    lastHeartbeatReceived_ = std::chrono::steady_clock::now();
    lastHeartbeatSent_     = std::chrono::steady_clock::now();

    // Randomize election timeout so nodes don't all fire simultaneously.
    // Seed with nodeId for determinism; range 150–300 ms.
    std::mt19937 rng(nodeId_);
    std::uniform_int_distribution<int> dist(150, 300);
    electionTimeoutMs_ = dist(rng);
}

// ── Server entry point ────────────────────────────────────────────────────────

void RaftNode::start(int port) {
    myPort_ = port;
    nodeId_ = port;
    myAddr_ = "127.0.0.1:" + std::to_string(port);

    if (!server_.start(port)) {
        std::cerr << "RaftNode: failed to start on port " << port << std::endl;
        return;
    }
    running_ = true;
    std::cout << "RaftNode " << port << ": started (FOLLOWER, election timeout "
              << electionTimeoutMs_ << "ms)" << std::endl;

    timerThread_ = std::thread([this]() { timerLoop(); });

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
    // Wait for in-flight client handlers, then join the timer thread
    {
        std::unique_lock<std::mutex> lock(handlersMutex_);
        handlersCv_.wait(lock, [this]() { return activeHandlers_.load() == 0; });
    }
    if (timerThread_.joinable()) timerThread_.join();
}

// ── Timer: election timeout / heartbeat ───────────────────────────────────────

void RaftNode::timerLoop() {
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        bool electionDue  = false;
        bool heartbeatDue = false;
        {
            std::lock_guard<std::mutex> lock(raftMutex_);
            auto now = std::chrono::steady_clock::now();

            if (role_ == Role::LEADER) {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - lastHeartbeatSent_).count();
                if (ms >= 50) {
                    heartbeatDue = true;
                    lastHeartbeatSent_ = now;
                }
            } else {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - lastHeartbeatReceived_).count();
                if (ms >= electionTimeoutMs_) {
                    electionDue = true;
                }
            }
        }

        if (heartbeatDue) sendHeartbeats();
        if (electionDue)  startElection();
    }
}

// ── Election ──────────────────────────────────────────────────────────────────

void RaftNode::startElection() {
    int term, lastIdx, lastTm;
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ == Role::LEADER) return;
        currentTerm_++;
        votedFor_ = nodeId_;
        role_     = Role::CANDIDATE;
        leaderAddr_.clear();
        term    = currentTerm_;
        lastIdx = lastLogIndex();
        lastTm  = lastLogTerm();
        lastHeartbeatReceived_ = std::chrono::steady_clock::now();
        // re-randomize timeout to avoid repeated split votes
        std::mt19937 rng(nodeId_ ^ currentTerm_);
        std::uniform_int_distribution<int> dist(150, 300);
        electionTimeoutMs_ = dist(rng);
    }
    std::cout << "RaftNode " << myPort_ << ": election for term " << term << std::endl;

    int votes   = 1;  // vote for self
    int majority = static_cast<int>(peers_.size() + 1) / 2 + 1;

    for (const auto& peer : peers_) {
        size_t colon = peer.find(':');
        if (colon == std::string::npos) continue;
        std::string ip   = peer.substr(0, colon);
        int         port = std::stoi(peer.substr(colon + 1));

        network::TCPClient tc;
        if (!tc.connect(ip, port)) continue;

        std::string req = "REQUEST_VOTE term=" + std::to_string(term) +
                          " candidateId=" + std::to_string(nodeId_) +
                          " lastLogIndex=" + std::to_string(lastIdx) +
                          " lastLogTerm=" + std::to_string(lastTm);
        if (!tc.sendMessage(req)) { tc.close(); continue; }
        std::string resp = tc.recvMessage();
        tc.close();

        if (resp.size() >= 12 && resp.substr(0, 12) == "VOTE_GRANTED") {
            ++votes;
        } else if (resp.size() >= 11 && resp.substr(0, 11) == "VOTE_DENIED") {
            // resp: "VOTE_DENIED <term>"
            int respTerm = std::stoi(resp.substr(12));
            stepDownIfHigherTerm(respTerm);
            std::lock_guard<std::mutex> lock(raftMutex_);
            if (role_ != Role::CANDIDATE) return;
        }

        if (votes >= majority) break;
    }

    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::CANDIDATE || currentTerm_ != term) return;

        if (votes >= majority) {
            role_      = Role::LEADER;
            leaderAddr_ = myAddr_;
            lastHeartbeatSent_ = std::chrono::steady_clock::now();

            // Initialise leader per-follower state
            int nextIdx = lastLogIndex() + 1;
            for (const auto& peer : peers_) {
                nextIndex_[peer]  = nextIdx;
                matchIndex_[peer] = 0;
            }

            // Append a no-op to drive commitment of previous-term entries
            log_.push_back({currentTerm_, ""});
            std::cout << "RaftNode " << myPort_ << ": became LEADER (term " << currentTerm_ << ")" << std::endl;
        }
        // else: split vote — wait for next election timeout
    }

    // Broadcast no-op immediately if we just became leader
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ == Role::LEADER) {
            lastHeartbeatSent_ = std::chrono::steady_clock::time_point{};  // force immediate heartbeat
        }
    }
}

// ── Heartbeats (leader → followers) ──────────────────────────────────────────

void RaftNode::sendHeartbeats() {
    // Snapshot leader state under lock — then do all TCP without holding the lock
    int term, leaderCommit;
    std::vector<std::string> peers;
    std::map<std::string, int> nextIdx;
    std::vector<LogEntry> logCopy;

    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER) return;
        term         = currentTerm_;
        leaderCommit = commitIndex_;
        peers        = peers_;
        nextIdx      = nextIndex_;
        logCopy      = log_;
    }

    // Send synchronously — peers are on localhost so connect/refuse is near-instant
    for (const auto& peer : peers) {
        if (!running_) return;

        int ni       = nextIdx.count(peer) ? nextIdx.at(peer) : static_cast<int>(logCopy.size());
        int prevIdx  = ni - 1;
        int prevTerm = (prevIdx >= 0 && prevIdx < static_cast<int>(logCopy.size()))
                           ? logCopy[prevIdx].term : 0;
        std::vector<LogEntry> entries;
        for (int i = ni; i < static_cast<int>(logCopy.size()); ++i) entries.push_back(logCopy[i]);

        auto res = sendAppendEntries(peer, term, nodeId_, prevIdx, prevTerm, entries, leaderCommit);

        if (!res.success) {
            stepDownIfHigherTerm(res.term);
            if (res.term <= term) {
                std::lock_guard<std::mutex> lock(raftMutex_);
                if (role_ == Role::LEADER && nextIndex_.count(peer) && nextIndex_[peer] > 1)
                    nextIndex_[peer]--;
            }
        } else {
            std::lock_guard<std::mutex> lock(raftMutex_);
            if (role_ == Role::LEADER) {
                nextIndex_[peer]  = res.matchIndex + 1;
                matchIndex_[peer] = res.matchIndex;
                // Advance commitIndex if a new majority has the entry
                for (int n = static_cast<int>(log_.size()) - 1; n > commitIndex_; --n) {
                    if (log_[n].term == currentTerm_) {
                        int cnt = 1;
                        for (const auto& kv : matchIndex_) if (kv.second >= n) cnt++;
                        if (cnt >= static_cast<int>(peers_.size() + 1) / 2 + 1) {
                            commitIndex_ = n;
                            break;
                        }
                    }
                }
            }
        }
    }
    applyLog();
}

// ── Low-level AppendEntries RPC (pure TCP, no locks) ─────────────────────────

RaftNode::AEResult RaftNode::sendAppendEntries(const std::string& peerAddr,
                                                int term, int leaderId,
                                                int prevLogIndex, int prevLogTerm,
                                                const std::vector<LogEntry>& entries,
                                                int leaderCommit) {
    size_t colon = peerAddr.find(':');
    if (colon == std::string::npos) return {};
    std::string ip   = peerAddr.substr(0, colon);
    int         port = std::stoi(peerAddr.substr(colon + 1));

    // Build message: header line + one line per entry
    std::string msg = "APPEND_ENTRIES term=" + std::to_string(term) +
                      " leaderId=" + std::to_string(leaderId) +
                      " prevLogIndex=" + std::to_string(prevLogIndex) +
                      " prevLogTerm=" + std::to_string(prevLogTerm) +
                      " leaderCommit=" + std::to_string(leaderCommit) +
                      " entries=" + std::to_string(entries.size());
    for (const auto& e : entries)
        msg += "\n" + std::to_string(e.term) + "|" + e.command;

    network::TCPClient tc;
    if (!tc.connect(ip, port)) return {};
    if (!tc.sendMessage(msg)) { tc.close(); return {}; }
    std::string resp = tc.recvMessage();
    tc.close();

    AEResult res;
    if (resp.size() >= 14 && resp.substr(0, 14) == "APPEND_SUCCESS") {
        // "APPEND_SUCCESS <term> <matchIndex>"
        std::istringstream iss(resp.substr(15));
        iss >> res.term >> res.matchIndex;
        res.success = true;
    } else if (resp.size() >= 11 && resp.substr(0, 11) == "APPEND_FAIL") {
        std::istringstream iss(resp.substr(12));
        iss >> res.term;
    }
    return res;
}

// ── Replicate entry to quorum (used in write path) ───────────────────────────

bool RaftNode::replicateToQuorum(int entryIndex, int term) {
    // Snapshot what we need under lock
    std::vector<std::string> peers;
    std::map<std::string, int> nextIdx;
    std::vector<LogEntry> logCopy;
    int commitIdx;

    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER || currentTerm_ != term) return false;
        peers    = peers_;
        nextIdx  = nextIndex_;
        logCopy  = log_;
        commitIdx = commitIndex_;
    }

    int votes    = 1;  // self
    int majority = static_cast<int>(peers.size() + 1) / 2 + 1;

    for (const auto& peer : peers) {
        int ni       = nextIdx.count(peer) ? nextIdx.at(peer) : entryIndex;
        int prevIdx  = ni - 1;
        int prevTerm = (prevIdx >= 0 && prevIdx < static_cast<int>(logCopy.size()))
                           ? logCopy[prevIdx].term : 0;

        std::vector<LogEntry> entries;
        for (int i = ni; i <= entryIndex && i < static_cast<int>(logCopy.size()); ++i)
            entries.push_back(logCopy[i]);

        auto res = sendAppendEntries(peer, term, nodeId_, prevIdx, prevTerm, entries, commitIdx);

        if (res.success) {
            ++votes;
            std::lock_guard<std::mutex> lock(raftMutex_);
            nextIndex_[peer]  = res.matchIndex + 1;
            matchIndex_[peer] = res.matchIndex;
        } else {
            stepDownIfHigherTerm(res.term);
            std::lock_guard<std::mutex> lock(raftMutex_);
            if (role_ != Role::LEADER) return false;
            if (nextIndex_.count(peer) && nextIndex_[peer] > 1) nextIndex_[peer]--;
        }

        if (votes >= majority) break;
    }

    if (votes >= majority) {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ == Role::LEADER && currentTerm_ == term) {
            commitIndex_ = std::max(commitIndex_, entryIndex);
            return true;
        }
    }
    return false;
}

// ── State machine ─────────────────────────────────────────────────────────────

void RaftNode::applyLog() {
    while (true) {
        int idx;
        std::string cmd;
        {
            std::lock_guard<std::mutex> lock(raftMutex_);
            if (lastApplied_ >= commitIndex_) return;
            ++lastApplied_;
            idx = lastApplied_;
            if (idx >= static_cast<int>(log_.size())) { --lastApplied_; return; }
            cmd = log_[idx].command;
        }
        if (!cmd.empty()) applyCommand(cmd);
    }
}

void RaftNode::applyCommand(const std::string& cmd) {
    std::istringstream iss(cmd);
    std::string op;
    iss >> op;

    if (op == "PUT") {
        common::FileMetadata meta;
        std::string hashesStr;
        if (!(iss >> meta.filename >> meta.fileSize >> meta.chunkSize
                  >> meta.totalChunks >> meta.rootHash >> hashesStr)) return;
        std::istringstream hs(hashesStr);
        std::string h;
        while (std::getline(hs, h, ',')) if (!h.empty()) meta.chunkHashes.push_back(h);
        std::lock_guard<std::mutex> lock(storeMutex_);
        metadataStore_[meta.filename] = std::move(meta);

    } else if (op == "DELETE") {
        std::string filename;
        if (!(iss >> filename)) return;
        std::lock_guard<std::mutex> lock(storeMutex_);
        metadataStore_.erase(filename);
    }
    // no-op ("") is silently skipped
}

// ── Client request handler ────────────────────────────────────────────────────

void RaftNode::handleClient(int clientId) {
    while (running_) {
        std::string msg = server_.recvMessage(clientId);
        if (msg.empty()) break;

        std::istringstream iss(msg);
        std::string op;
        iss >> op;

        if (op == "PUT") {
            handlePut(clientId, msg);
        } else if (op == "GET") {
            std::string filename;
            if (iss >> filename) handleGet(clientId, filename);
            else server_.sendMessage(clientId, "ERROR");
        } else if (op == "LIST") {
            handleList(clientId);
        } else if (op == "DELETE") {
            std::string filename;
            if (iss >> filename) handleDelete(clientId, msg);
            else server_.sendMessage(clientId, "ERROR");
        } else if (op == "DUMP") {
            handleDump(clientId);
        } else if (op == "REQUEST_VOTE") {
            handleRequestVote(clientId, msg);
        } else if (op == "APPEND_ENTRIES") {
            handleAppendEntries(clientId, msg);
        } else if (op == "PING") {
            server_.sendMessage(clientId, "PONG");
        } else if (op == "GET_STATUS") {
            std::string roleStr;
            {
                std::lock_guard<std::mutex> lock(raftMutex_);
                switch (role_) {
                    case Role::LEADER:    roleStr = "LEADER";    break;
                    case Role::CANDIDATE: roleStr = "CANDIDATE"; break;
                    default:              roleStr = "FOLLOWER";  break;
                }
            }
            server_.sendMessage(clientId, "ROLE=" + roleStr + " TERM=" + std::to_string(currentTerm_));
        } else if (op == "DIE") {
            running_ = false;
            server_.stop();
            break;
        } else {
            server_.sendMessage(clientId, "ERROR");
        }
    }
    server_.closeClient(clientId);
}

// ── Raft RPC handlers ─────────────────────────────────────────────────────────

void RaftNode::handleRequestVote(int clientId, const std::string& msg) {
    // Parse: REQUEST_VOTE term=<N> candidateId=<N> lastLogIndex=<N> lastLogTerm=<N>
    int term = 0, candidateId = 0, lastLogIdx = 0, lastLogTm = 0;
    std::istringstream iss(msg);
    std::string tok;
    while (iss >> tok) {
        auto eq = tok.find('=');
        if (eq == std::string::npos) continue;
        std::string key = tok.substr(0, eq);
        int val = std::stoi(tok.substr(eq + 1));
        if (key == "term")         term        = val;
        else if (key == "candidateId")  candidateId = val;
        else if (key == "lastLogIndex") lastLogIdx  = val;
        else if (key == "lastLogTerm")  lastLogTm   = val;
    }

    std::lock_guard<std::mutex> lock(raftMutex_);

    if (term > currentTerm_) {
        currentTerm_ = term;
        votedFor_    = -1;
        role_        = Role::FOLLOWER;
        leaderAddr_.clear();
    }

    bool grantVote = false;
    if (term >= currentTerm_ && (votedFor_ == -1 || votedFor_ == candidateId)) {
        bool logOk = (lastLogTm > lastLogTerm()) ||
                     (lastLogTm == lastLogTerm() && lastLogIdx >= lastLogIndex());
        if (logOk) {
            votedFor_ = candidateId;
            grantVote = true;
            lastHeartbeatReceived_ = std::chrono::steady_clock::now();
        }
    }

    std::string resp = (grantVote ? "VOTE_GRANTED " : "VOTE_DENIED ") +
                       std::to_string(currentTerm_);
    server_.sendMessage(clientId, resp);
}

void RaftNode::handleAppendEntries(int clientId, const std::string& msg) {
    // Header: APPEND_ENTRIES term=<N> leaderId=<N> prevLogIndex=<N> prevLogTerm=<N>
    //                        leaderCommit=<N> entries=<N>
    // Followed by entry lines: "<entryTerm>|<command>"
    int term = 0, leaderId = 0, prevLogIndex = 0, prevLogTerm = 0;
    int leaderCommit = 0, entryCount = 0;

    std::istringstream fullIss(msg);
    std::string headerLine;
    std::getline(fullIss, headerLine);

    std::istringstream hiss(headerLine);
    std::string tok;
    while (hiss >> tok) {
        auto eq = tok.find('=');
        if (eq == std::string::npos) continue;
        std::string key = tok.substr(0, eq);
        int val = std::stoi(tok.substr(eq + 1));
        if      (key == "term")         term         = val;
        else if (key == "leaderId")     leaderId     = val;
        else if (key == "prevLogIndex") prevLogIndex = val;
        else if (key == "prevLogTerm")  prevLogTerm  = val;
        else if (key == "leaderCommit") leaderCommit = val;
        else if (key == "entries")      entryCount   = val;
    }

    // Parse entries
    std::vector<LogEntry> entries;
    for (int i = 0; i < entryCount; ++i) {
        std::string line;
        if (!std::getline(fullIss, line)) break;
        auto pipe = line.find('|');
        if (pipe == std::string::npos) continue;
        LogEntry e;
        e.term    = std::stoi(line.substr(0, pipe));
        e.command = line.substr(pipe + 1);
        entries.push_back(std::move(e));
    }

    std::unique_lock<std::mutex> lock(raftMutex_);

    // Reject stale terms
    if (term < currentTerm_) {
        server_.sendMessage(clientId, "APPEND_FAIL " + std::to_string(currentTerm_));
        return;
    }

    // Valid leader: update state
    if (term > currentTerm_) {
        currentTerm_ = term;
        votedFor_    = -1;
    }
    role_       = Role::FOLLOWER;
    leaderAddr_ = "127.0.0.1:" + std::to_string(leaderId);
    lastHeartbeatReceived_ = std::chrono::steady_clock::now();

    // Consistency check at prevLogIndex
    if (prevLogIndex > 0) {
        if (prevLogIndex >= static_cast<int>(log_.size())) {
            server_.sendMessage(clientId, "APPEND_FAIL " + std::to_string(currentTerm_));
            return;
        }
        if (log_[prevLogIndex].term != prevLogTerm) {
            log_.resize(prevLogIndex);
            server_.sendMessage(clientId, "APPEND_FAIL " + std::to_string(currentTerm_));
            return;
        }
    }

    // Append new entries (skip already-consistent ones)
    int insertAt = prevLogIndex + 1;
    for (const auto& e : entries) {
        if (insertAt < static_cast<int>(log_.size())) {
            if (log_[insertAt].term != e.term) log_.resize(insertAt);
            else { ++insertAt; continue; }
        }
        log_.push_back(e);
        ++insertAt;
    }

    // Advance commit
    if (leaderCommit > commitIndex_)
        commitIndex_ = std::min(leaderCommit, static_cast<int>(log_.size()) - 1);

    int matchIdx = prevLogIndex + static_cast<int>(entries.size());
    lock.unlock();

    applyLog();

    server_.sendMessage(clientId, "APPEND_SUCCESS " + std::to_string(currentTerm_) +
                                  " " + std::to_string(matchIdx));
}

// ── Client-facing metadata operations ────────────────────────────────────────

void RaftNode::handlePut(int clientId, const std::string& command) {
    int entryIndex, term;
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER) { redirectToLeader(clientId); return; }
        log_.push_back({currentTerm_, command});
        entryIndex = static_cast<int>(log_.size()) - 1;
        term       = currentTerm_;
    }

    if (replicateToQuorum(entryIndex, term)) {
        applyLog();
        server_.sendMessage(clientId, "ACK");
    } else {
        // Roll back the uncommitted entry
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (static_cast<int>(log_.size()) - 1 == entryIndex)
            log_.resize(entryIndex);
        server_.sendMessage(clientId, "ERROR_NO_MAJORITY");
    }
}

void RaftNode::handleDelete(int clientId, const std::string& command) {
    int entryIndex, term;
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER) { redirectToLeader(clientId); return; }
        log_.push_back({currentTerm_, command});
        entryIndex = static_cast<int>(log_.size()) - 1;
        term       = currentTerm_;
    }

    if (replicateToQuorum(entryIndex, term)) {
        applyLog();
        server_.sendMessage(clientId, "ACK");
    } else {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (static_cast<int>(log_.size()) - 1 == entryIndex)
            log_.resize(entryIndex);
        server_.sendMessage(clientId, "ERROR_NO_MAJORITY");
    }
}

void RaftNode::handleGet(int clientId, const std::string& filename) {
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER) { redirectToLeader(clientId); return; }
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
    server_.sendMessage(clientId,
        "FOUND " + std::to_string(meta.fileSize) + " " + std::to_string(meta.chunkSize) +
        " "      + std::to_string(meta.totalChunks) + " " + meta.rootHash + " " + hashesStr);
}

void RaftNode::handleList(int clientId) {
    {
        std::lock_guard<std::mutex> lock(raftMutex_);
        if (role_ != Role::LEADER) { redirectToLeader(clientId); return; }
    }
    std::vector<common::FileMetadata> entries;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        for (const auto& kv : metadataStore_) entries.push_back(kv.second);
    }
    if (entries.empty()) { server_.sendMessage(clientId, "NO_FILES"); return; }

    std::string resp = "FILES";
    for (const auto& m : entries)
        resp += "\n" + m.filename + " " + std::to_string(m.fileSize) +
                " "  + std::to_string(m.totalChunks) + " " + m.rootHash;
    server_.sendMessage(clientId, resp);
}

void RaftNode::handleDump(int clientId) {
    // Any node can serve DUMP (used for peer recovery)
    std::vector<common::FileMetadata> entries;
    {
        std::lock_guard<std::mutex> lock(storeMutex_);
        for (const auto& kv : metadataStore_) entries.push_back(kv.second);
    }
    if (entries.empty()) { server_.sendMessage(clientId, "DUMP_EMPTY"); return; }

    std::string resp = "DUMP_DATA";
    for (const auto& m : entries) {
        std::string hs;
        for (size_t i = 0; i < m.chunkHashes.size(); ++i) {
            if (i > 0) hs += ",";
            hs += m.chunkHashes[i];
        }
        resp += "\n" + m.filename + " " + std::to_string(m.fileSize) +
                " "  + std::to_string(m.chunkSize) + " " + std::to_string(m.totalChunks) +
                " "  + m.rootHash + " " + hs;
    }
    server_.sendMessage(clientId, resp);
}

// ── Helpers ───────────────────────────────────────────────────────────────────

int RaftNode::lastLogIndex() const {
    return static_cast<int>(log_.size()) - 1;
}

int RaftNode::lastLogTerm() const {
    return log_.empty() ? 0 : log_.back().term;
}

void RaftNode::becomeFollower(int term) {
    currentTerm_ = term;
    votedFor_    = -1;
    role_        = Role::FOLLOWER;
    leaderAddr_.clear();
    lastHeartbeatReceived_ = std::chrono::steady_clock::now();
}

void RaftNode::stepDownIfHigherTerm(int term) {
    std::lock_guard<std::mutex> lock(raftMutex_);
    if (term > currentTerm_) {
        currentTerm_ = term;
        votedFor_    = -1;
        role_        = Role::FOLLOWER;
        leaderAddr_.clear();
    }
}

void RaftNode::redirectToLeader(int clientId) {
    if (leaderAddr_.empty())
        server_.sendMessage(clientId, "REDIRECT_UNKNOWN");
    else
        server_.sendMessage(clientId, "REDIRECT " + leaderAddr_);
}

}  // namespace metadata
}  // namespace dfs
