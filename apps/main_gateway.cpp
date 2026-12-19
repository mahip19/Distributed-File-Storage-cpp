// main_gateway.cpp — HTTP/JSON gateway for the distributed file store.
//
// Wraps the existing dfs::client::Client and exposes a small REST API that a
// web UI can call to upload/download files and, crucially, to *see* how each
// file is split into chunks and where those chunks land on the consistent-hash
// ring. It speaks the same TCP protocol to the cluster that the CLI does — no
// protocol is duplicated; only a JSON surface is added on top.
//
// Endpoints:
//   GET    /api/health
//   GET    /api/topology                 storage + metadata nodes, ring positions, health
//   GET    /api/files                    list stored files
//   POST   /api/upload   (multipart)     upload a file, returns chunk->node placement
//   GET    /api/files/:name/placement    placement for an already-stored file
//   GET    /api/download/:name           download a file
//   DELETE /api/files/:name              delete a file
//
// Static files under web/dist (if present) are served at / so the whole thing
// can run as a single binary in production.

#include "httplib.h"

#include "client/client.hpp"
#include "common/file_utils.hpp"

#include <arpa/inet.h>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace {

// ── config (matches the CLI defaults) ────────────────────────────────────────
const std::vector<std::string> kStorageNodes  = {"127.0.0.1:8001", "127.0.0.1:8002"};
const std::vector<std::string> kMetadataNodes = {"127.0.0.1:9001", "127.0.0.1:9002", "127.0.0.1:9003"};

// Client is not thread-safe, so hand out fresh instances (construction just
// rebuilds the DHT ring from the static node list — cheap).
dfs::client::Client makeClient() {
    return dfs::client::Client(kStorageNodes, kMetadataNodes);
}

// ── tiny JSON helpers (structures are simple; no dependency needed) ───────────
std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

std::string jstr(const std::string& s) { return "\"" + jsonEscape(s) + "\""; }

// Map a signed ring position to [0,1) preserving the ring's ascending order,
// so the frontend can lay nodes/chunks out around a circle exactly matching
// std::map ordering (and therefore real successor-list placement).
double ringAngle01(int pos) {
    const double lo = static_cast<double>(std::numeric_limits<int>::min());
    const double span = 4294967296.0;  // 2^32
    return (static_cast<double>(pos) - lo) / span;
}

// ── cluster health probes (same opcodes the CLI status uses) ─────────────────
// Uses raw sockets with a short timeout so a wedged/slow node can never hang
// the UI — dfs::network::TCPClient has no read timeout and would block forever.
std::string probe(const std::string& addr, const std::string& msg, int timeoutMs = 400) {
    size_t colon = addr.find(':');
    if (colon == std::string::npos) return "";
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(std::stoi(addr.substr(colon + 1))));
    ::inet_pton(AF_INET, addr.substr(0, colon).c_str(), &sa.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) { ::close(fd); return ""; }

    uint32_t len = htonl(static_cast<uint32_t>(msg.size()));
    if (::send(fd, &len, 4, 0) != 4 || ::send(fd, msg.data(), msg.size(), 0) != (ssize_t)msg.size()) {
        ::close(fd);
        return "";
    }
    uint32_t rlen = 0;
    if (::recv(fd, &rlen, 4, MSG_WAITALL) != 4) { ::close(fd); return ""; }
    rlen = ntohl(rlen);
    std::string out(rlen, '\0');
    size_t got = 0;
    while (got < rlen) {
        ssize_t n = ::recv(fd, &out[got], rlen - got, 0);
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(got);
    return out;
}

bool pingNode(const std::string& addr) {
    return probe(addr, "PING") == "PONG";
}

std::string metadataRole(const std::string& addr) {
    std::string reply = probe(addr, "GET_STATUS");
    if (reply.empty()) return "down";
    // reply like: ROLE=LEADER TERM=3   or   ROLE=FOLLOWER ...
    size_t p = reply.find("ROLE=");
    if (p == std::string::npos) return "unknown";
    std::string role = reply.substr(p + 5);
    size_t sp = role.find_first_of(" \t\r\n");
    if (sp != std::string::npos) role = role.substr(0, sp);
    return role;
}

// Build the chunk->node placement JSON array for a file's metadata.
std::string placementJson(const dfs::client::Client& client, const dfs::common::FileMetadata& meta) {
    std::ostringstream os;
    os << "[";
    for (size_t i = 0; i < meta.chunkHashes.size(); ++i) {
        const std::string& h = meta.chunkHashes[i];
        // last chunk may be short
        int64_t size = meta.chunkSize;
        if (i + 1 == meta.chunkHashes.size() && meta.totalChunks > 0) {
            int64_t used = static_cast<int64_t>(meta.chunkSize) * (meta.totalChunks - 1);
            size = meta.fileSize - used;
            if (size <= 0) size = meta.chunkSize;
        }
        int pos = client.ringPositionOf(h);
        auto nodes = client.nodesForChunk(h, 2);
        if (i) os << ",";
        os << "{"
           << "\"index\":" << i << ","
           << "\"hash\":" << jstr(h) << ","
           << "\"size\":" << size << ","
           << "\"pos\":" << pos << ","
           << "\"angle01\":" << ringAngle01(pos) << ","
           << "\"nodes\":[";
        for (size_t n = 0; n < nodes.size(); ++n) {
            int npos = client.ringPositionOf(nodes[n]);
            if (n) os << ",";
            os << "{"
               << "\"addr\":" << jstr(nodes[n]) << ","
               << "\"role\":" << jstr(n == 0 ? "primary" : "replica") << ","
               << "\"pos\":" << npos << ","
               << "\"angle01\":" << ringAngle01(npos)
               << "}";
        }
        os << "]}";
    }
    os << "]";
    return os.str();
}

void addCors(httplib::Response& res) {
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    res.set_header("Access-Control-Allow-Headers", "Content-Type");
}

int64_t fileSizeOf(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
}

}  // namespace

int main(int argc, char* argv[]) {
    int port = (argc >= 2) ? std::stoi(argv[1]) : 8080;
    std::string webRoot = (argc >= 3) ? argv[2] : "web/dist";
    std::string uploadDir = "/tmp/dfs_gateway";
    ::mkdir(uploadDir.c_str(), 0755);

    httplib::Server svr;

    // CORS preflight
    svr.Options(R"(/.*)", [](const httplib::Request&, httplib::Response& res) {
        addCors(res);
        res.status = 204;
    });

    svr.Get("/api/health", [](const httplib::Request&, httplib::Response& res) {
        addCors(res);
        res.set_content("{\"status\":\"ok\"}", "application/json");
    });

    // Cluster topology + live health, with ring positions for the ring viz.
    svr.Get("/api/topology", [](const httplib::Request&, httplib::Response& res) {
        addCors(res);
        auto client = makeClient();
        std::ostringstream os;
        os << "{\"replicationFactor\":2,\"chunkSize\":" << dfs::common::CHUNK_SIZE << ",";
        os << "\"storage\":[";
        auto ring = client.ringLayout();
        for (size_t i = 0; i < ring.size(); ++i) {
            const auto& addr = ring[i].second;
            bool alive = pingNode(addr);
            if (i) os << ",";
            os << "{\"addr\":" << jstr(addr) << ",\"pos\":" << ring[i].first
               << ",\"angle01\":" << ringAngle01(ring[i].first)
               << ",\"alive\":" << (alive ? "true" : "false") << "}";
        }
        os << "],\"metadata\":[";
        const auto& md = client.getMetadataNodes();
        for (size_t i = 0; i < md.size(); ++i) {
            std::string role = metadataRole(md[i]);
            if (i) os << ",";
            os << "{\"addr\":" << jstr(md[i]) << ",\"role\":" << jstr(role)
               << ",\"alive\":" << (role == "down" ? "false" : "true") << "}";
        }
        os << "]}";
        res.set_content(os.str(), "application/json");
    });

    svr.Get("/api/files", [](const httplib::Request&, httplib::Response& res) {
        addCors(res);
        auto client = makeClient();
        auto files = client.listFiles();
        std::ostringstream os;
        os << "[";
        for (size_t i = 0; i < files.size(); ++i) {
            const auto& f = files[i];
            if (i) os << ",";
            os << "{\"filename\":" << jstr(f.filename)
               << ",\"fileSize\":" << f.fileSize
               << ",\"totalChunks\":" << f.totalChunks
               << ",\"rootHash\":" << jstr(f.rootHash) << "}";
        }
        os << "]";
        res.set_content(os.str(), "application/json");
    });

    // Upload: save the multipart body, push it through the real client, then
    // return the full chunk->node placement so the UI can animate it.
    svr.Post("/api/upload", [&](const httplib::Request& req, httplib::Response& res) {
        addCors(res);
        if (!req.has_file("file")) {
            res.status = 400;
            res.set_content("{\"error\":\"missing 'file' field\"}", "application/json");
            return;
        }
        const auto& file = req.get_file_value("file");
        std::string name = file.filename.empty() ? "upload.bin" : file.filename;
        std::string path = uploadDir + "/" + name;
        {
            std::ofstream out(path, std::ios::binary);
            out.write(file.content.data(), static_cast<std::streamsize>(file.content.size()));
        }

        auto client = makeClient();
        client.uploadFile(path);
        auto meta = client.statFile(name);
        if (meta.filename.empty()) {
            res.status = 500;
            res.set_content("{\"error\":\"upload failed (cluster down?)\"}", "application/json");
            return;
        }
        std::ostringstream os;
        os << "{"
           << "\"filename\":" << jstr(meta.filename) << ","
           << "\"cid\":" << jstr(meta.rootHash) << ","
           << "\"fileSize\":" << meta.fileSize << ","
           << "\"chunkSize\":" << meta.chunkSize << ","
           << "\"totalChunks\":" << meta.totalChunks << ","
           << "\"timings\":{"
           << "\"chunkUploadMs\":" << client.lastChunkUploadDuration << ","
           << "\"metadataUploadMs\":" << client.lastMetadataUploadDuration << ","
           << "\"totalMs\":" << client.lastTotalUploadDuration << "},"
           << "\"chunks\":" << placementJson(client, meta)
           << "}";
        res.set_content(os.str(), "application/json");
    });

    // Placement for an already-stored file (used to visualize a download).
    svr.Get(R"(/api/files/([^/]+)/placement)", [](const httplib::Request& req, httplib::Response& res) {
        addCors(res);
        auto client = makeClient();
        std::string name = req.matches[1];
        auto meta = client.statFile(name);
        if (meta.filename.empty()) {
            res.status = 404;
            res.set_content("{\"error\":\"not found\"}", "application/json");
            return;
        }
        std::ostringstream os;
        os << "{"
           << "\"filename\":" << jstr(meta.filename) << ","
           << "\"cid\":" << jstr(meta.rootHash) << ","
           << "\"fileSize\":" << meta.fileSize << ","
           << "\"chunkSize\":" << meta.chunkSize << ","
           << "\"totalChunks\":" << meta.totalChunks << ","
           << "\"chunks\":" << placementJson(client, meta)
           << "}";
        res.set_content(os.str(), "application/json");
    });

    svr.Get(R"(/api/download/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        addCors(res);
        auto client = makeClient();
        std::string name = req.matches[1];
        std::string outPath = uploadDir + "/dl_" + name;
        client.downloadFile(name, outPath);
        int64_t sz = fileSizeOf(outPath);
        if (sz < 0) {
            res.status = 404;
            res.set_content("{\"error\":\"not found\"}", "application/json");
            return;
        }
        std::ifstream in(outPath, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        res.set_header("Content-Disposition", "attachment; filename=\"" + name + "\"");
        res.set_content(body, "application/octet-stream");
    });

    svr.Delete(R"(/api/files/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        addCors(res);
        auto client = makeClient();
        std::string name = req.matches[1];
        bool ok = client.deleteFile(name);
        res.status = ok ? 200 : 404;
        res.set_content(ok ? "{\"deleted\":true}" : "{\"error\":\"not found\"}", "application/json");
    });

    // Serve the built web UI (if present) so this can run as one binary.
    svr.set_mount_point("/", webRoot);

    std::cout << "DFS gateway listening on http://127.0.0.1:" << port << "\n";
    std::cout << "  storage:  ";
    for (auto& s : kStorageNodes) std::cout << s << " ";
    std::cout << "\n  metadata: ";
    for (auto& m : kMetadataNodes) std::cout << m << " ";
    std::cout << "\n  web root: " << webRoot << " (served at /)\n";
    if (!svr.listen("0.0.0.0", port)) {
        std::cerr << "Failed to bind port " << port << "\n";
        return 1;
    }
    return 0;
}
