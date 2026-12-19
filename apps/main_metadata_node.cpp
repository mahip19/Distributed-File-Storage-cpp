#include "common/node_config.hpp"
#include "metadata/raft_node.hpp"
#include <algorithm>
#include <iostream>
#include <cstdlib>

int main(int argc, char* argv[]) {
    if (argc != 3) {
        std::cout << "Usage: " << argv[0] << " <config_file> <node_id>" << std::endl;
        return 1;
    }
    std::string configFile = argv[1];
    int nodeId = std::stoi(argv[2]);
    dfs::common::NodeConfig config(configFile, nodeId);
    dfs::common::NodeInfo myNode = config.getMyNode();
    if (myNode.port == 0 && myNode.host.empty()) {
        std::cerr << "Error: Node ID " << nodeId << " not found in config file." << std::endl;
        return 1;
    }

    // Collect all metadata nodes (id >= 11), sorted by id
    auto allNodes = config.getAllNodes();
    std::vector<dfs::common::NodeInfo> metadataNodes;
    for (const auto& n : allNodes) {
        if (n.id >= 11) metadataNodes.push_back(n);
    }
    std::sort(metadataNodes.begin(), metadataNodes.end(),
              [](const dfs::common::NodeInfo& a, const dfs::common::NodeInfo& b) {
                  return a.id < b.id;
              });

    // Peers = all other metadata nodes
    std::vector<std::string> peers;
    for (const auto& n : metadataNodes) {
        if (n.id != nodeId) peers.push_back(n.getAddress());
    }

    // nodeId = port (unique per node, used as Raft node identity)
    dfs::metadata::RaftNode node(myNode.port, peers);
    node.start(myNode.port);
    return 0;
}
