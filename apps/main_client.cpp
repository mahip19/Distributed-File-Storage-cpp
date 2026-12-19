#include "client/client.hpp"
#include "client/verify_files.hpp"
#include "network/tcp_client.hpp"
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

// ── helpers ──────────────────────────────────────────────────────────────────

static std::string formatSize(int64_t bytes) {
    if (bytes < 0) return "?";
    if (bytes < 1024) return std::to_string(bytes) + " B";
    if (bytes < 1024 * 1024)
        return std::to_string(bytes / 1024) + " KB";
    double mb = bytes / (1024.0 * 1024.0);
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << mb << " MB";
    return oss.str();
}

static std::string truncate(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n) + "...";
}

static void printHelp() {
    std::cout << "\n"
              << "  Commands:\n"
              << "    upload   <path>              Upload a file to the cluster\n"
              << "    download <name> <out-path>   Download a stored file\n"
              << "    list                         List all stored files\n"
              << "    info     <name>              Show detailed metadata for a file\n"
              << "    delete   <name>              Delete a file from the cluster\n"
              << "    verify   <path>              Compute and print the CID of a local file\n"
              << "    status                       Show health of all cluster nodes\n"
              << "    kill-node <port>             Send DIE to a metadata node (demo/testing)\n"
              << "    help                         Show this message\n"
              << "    exit                         Quit\n"
              << "\n";
}

static void runCommand(dfs::client::Client& client,
                       const std::string& cmd,
                       const std::vector<std::string>& args) {

    if (cmd == "upload") {
        if (args.empty()) { std::cout << "  Usage: upload <path>\n"; return; }
        std::cout << "  Uploading " << args[0] << "...\n";
        client.uploadFile(args[0]);

    } else if (cmd == "download") {
        if (args.size() < 2) { std::cout << "  Usage: download <name> <out-path>\n"; return; }
        std::cout << "  Downloading " << args[0] << "...\n";
        client.downloadFile(args[0], args[1]);

    } else if (cmd == "list") {
        auto files = client.listFiles();
        if (files.empty()) {
            std::cout << "  (no files stored)\n";
            return;
        }
        // header
        std::cout << "\n"
                  << "  " << std::left
                  << std::setw(28) << "Name"
                  << std::setw(10) << "Size"
                  << std::setw(8)  << "Chunks"
                  << "CID\n";
        std::cout << "  " << std::string(72, '-') << "\n";
        for (const auto& f : files) {
            std::cout << "  "
                      << std::left << std::setw(28) << truncate(f.filename, 26)
                      << std::setw(10) << formatSize(f.fileSize)
                      << std::setw(8)  << f.totalChunks
                      << truncate(f.rootHash, 20)
                      << "\n";
        }
        std::cout << "\n";

    } else if (cmd == "info") {
        if (args.empty()) { std::cout << "  Usage: info <name>\n"; return; }
        auto meta = client.statFile(args[0]);
        if (meta.filename.empty()) {
            std::cout << "  File not found: " << args[0] << "\n";
            return;
        }
        std::cout << "\n"
                  << "  Filename:  " << meta.filename << "\n"
                  << "  Size:      " << meta.fileSize << " bytes  (" << formatSize(meta.fileSize) << ")\n"
                  << "  Chunks:    " << meta.totalChunks << "  (" << formatSize(meta.chunkSize) << " each)\n"
                  << "  CID:       " << meta.rootHash << "\n"
                  << "  Chunk hashes:\n";
        for (size_t i = 0; i < meta.chunkHashes.size(); ++i) {
            std::cout << "    [" << i << "]  " << meta.chunkHashes[i] << "\n";
        }
        std::cout << "\n";

    } else if (cmd == "delete") {
        if (args.empty()) { std::cout << "  Usage: delete <name>\n"; return; }
        bool ok = client.deleteFile(args[0]);
        if (ok)
            std::cout << "  Deleted " << args[0] << "\n";
        else
            std::cout << "  Not found: " << args[0] << "\n";

    } else if (cmd == "verify") {
        if (args.empty()) { std::cout << "  Usage: verify <path>\n"; return; }
        std::string cid = dfs::client::computeCID(args[0]);
        if (cid.empty())
            std::cout << "  Error: could not read file\n";
        else
            std::cout << "  CID: " << cid << "\n";

    } else if (cmd == "status") {
        std::cout << "\n";
        client.printStatus();
        std::cout << "\n";

    } else if (cmd == "kill-node") {
        if (args.empty()) { std::cout << "  Usage: kill-node <port>\n"; return; }
        int port = std::stoi(args[0]);
        dfs::network::TCPClient tc;
        if (tc.connect("127.0.0.1", port) && tc.sendMessage("DIE")) {
            tc.recvMessage();
            tc.close();
            std::cout << "  Sent DIE to 127.0.0.1:" << port << "\n";
        } else {
            std::cout << "  Could not reach 127.0.0.1:" << port << "\n";
        }

    } else if (cmd == "help") {
        printHelp();

    } else {
        std::cout << "  Unknown command '" << cmd << "'. Type 'help' for a list of commands.\n";
    }
}

// ── entry point ──────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    std::vector<std::string> storageNodes  = {"127.0.0.1:8001", "127.0.0.1:8002"};
    std::vector<std::string> metadataNodes = {"127.0.0.1:9001", "127.0.0.1:9002", "127.0.0.1:9003"};

    dfs::client::Client client(storageNodes, metadataNodes);

    // ── non-interactive mode: single command from argv ────────────────────
    if (argc >= 2) {
        std::string cmd = argv[1];
        std::vector<std::string> args;
        for (int i = 2; i < argc; ++i) args.push_back(argv[i]);
        runCommand(client, cmd, args);
        return 0;
    }

    // ── interactive REPL ──────────────────────────────────────────────────
    std::cout << "DFS Shell  (type 'help' for commands, 'exit' to quit)\n";

    std::string line;
    while (true) {
        std::cout << "\ndfs> ";
        std::cout.flush();
        if (!std::getline(std::cin, line)) break;   // EOF

        // tokenize
        std::istringstream iss(line);
        std::string cmd;
        if (!(iss >> cmd)) continue;                // blank line

        if (cmd == "exit" || cmd == "quit") break;

        std::vector<std::string> args;
        std::string tok;
        while (iss >> tok) args.push_back(tok);

        runCommand(client, cmd, args);
    }

    std::cout << "Bye.\n";
    return 0;
}
