#pragma once

#include "Internal/Gentl.h"
#include "OneGenNode.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace onegen {

/** One cached node-map snapshot: the Root tree and direct snapshots of every node it reaches. */
struct NodeSnapshotSet {
  FeatureNode root;
  std::map<std::string, FeatureNode> nodes;
  bool cancelled = false;
};

/** Loads a module XML and reports failures before preserving the original exception. */
void load_remote_nodemap(NodeMap& map, Gentl& g, GenTL::PORT_HANDLE port,
                         std::string_view module = {},
                         std::function<void(std::string_view)> diagnostic = {});
/** @brief Loads an optional module map, returning false only when its port exposes no XML URLs; real load failures throw. */
bool load_optional_nodemap(NodeMap& map, Gentl& g, GenTL::PORT_HANDLE port,
                           std::string_view module = {},
                           std::function<void(std::string_view)> diagnostic = {});
void load_string_nodemap(NodeMap& map, const char* xml);

/**
 * Snapshots one node map's Root tree with the same content as snapshot(map.root()), while
 * observing each node's scalar fields at most once per pass. When collectNodes is set, nodes
 * holds direct snapshots for every scalar node reachable through the visible tree and its
 * selecting-feature graph. Returns cancelled when cancelled() becomes true between node reads.
 */
NodeSnapshotSet snapshot_nodes(const NodeMap& map,
    const std::function<bool()>& cancelled = {}, bool collectNodes = false);

}  // namespace onegen
