// Copyright 2026 Etienne Cimon
// SPDX-License-Identifier: MIT
#ifndef VERILATOR_V3DFGLINEAGE_H_
#define VERILATOR_V3DFGLINEAGE_H_

#include "V3Ast.h"

#include <unordered_map>

class DfgVertex;

// Compiler-process local. Never serialize addresses. Each optimized graph
// replaces the short-lived vertex map before conversion back to the AST.
namespace V3DfgLineage {
struct Origin final {
    std::string snapshot;
    size_t vertex;
    VNType op;
    int width;
    std::string dfgOp;  // A dynamic MUX also becomes AstSel.
};
inline std::unordered_map<const DfgVertex*, size_t>& vertices() {
    static std::unordered_map<const DfgVertex*, size_t> ids;
    return ids;
}
inline std::string& snapshot() {
    static std::string name;
    return name;
}
inline std::unordered_map<const FileLine*, Origin>& origins() {
    static std::unordered_map<const FileLine*, Origin> table;
    return table;
}
}  // namespace V3DfgLineage
#endif
