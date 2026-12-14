// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
// DESCRIPTION: Verilator: Skip stable per-instance combinational code
//
// Code available from: https://verilator.org
//
//*************************************************************************
//
// Copyright 2003-2023 by Wilson Snyder. This program is free software; you
// can redistribute it and/or modify it under the terms of either the GNU
// Lesser General Public License Version 3 or the Perl Artistic License
// Version 2.0.
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0
//
//*************************************************************************
// V3ClkSkip
//
// A gated core's always_ff already sits under its clock trigger. Its
// combinational copy does not: after inlining, every instance's input
// combo shares one function that the input region calls on every
// evaluation. Each inlined instance is guarded with a value compare of the
// nets that combo actually reads. A hash is not used; a collision would
// skip a real change. A free-running clock does not by itself keep the
// instance live unless that combo reads the clock.
//
// Clocked NBA functions are not guarded. They already run only on the
// edge, and a counter on that edge is not a pure function of its inputs.
// NBA MTasks are unchanged. The combo this skips is the serial input
// region, which is the part a clock gate does not remove.
//*************************************************************************

#include "config_build.h"
#include "verilatedos.h"

#include "V3ClkSkip.h"

#include "V3Ast.h"
#include "V3Global.h"
#include "V3PartitionGraph.h"
#include "V3Stats.h"

#include <algorithm>
#include <functional>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

VL_DEFINE_DEBUG_FUNCTIONS;

namespace {

constexpr int kMaxInputs = 64;
constexpr int kMaxBits = 4096;

bool guardFuncName(const string& name) {
    if (name.rfind("_ico_", 0) == 0) return true;
    // Multi-domain combo keeps the _comb tag in the active and NBA regions.
    // A single-clock sequent function also holds the edge update, so it stays.
    return name.find("_comb__") != string::npos;
}

bool impureNode(const AstNode* nodep) {
    if (!nodep->isPure() || nodep->isTimingControl()) return true;
    if (VN_IS(nodep, NodeStmt) && !VN_IS(nodep, Assign) && !VN_IS(nodep, AssignW)
        && !VN_IS(nodep, If) && !VN_IS(nodep, Comment)) return true;
    return VN_IS(nodep, CExpr) || VN_IS(nodep, CCall) || VN_IS(nodep, CMethodHard)
           || VN_IS(nodep, CMethodCall) || VN_IS(nodep, CNew) || VN_IS(nodep, UCFunc)
           || VN_IS(nodep, FuncRef)
           || VN_IS(nodep, TaskRef) || VN_IS(nodep, VarXRef) || VN_IS(nodep, Display)
           || VN_IS(nodep, Finish) || VN_IS(nodep, Stop) || VN_IS(nodep, MonitorOff)
           || VN_IS(nodep, FOpen) || VN_IS(nodep, FClose) || VN_IS(nodep, ReadMem)
           || VN_IS(nodep, WriteMem) || VN_IS(nodep, Rand) || VN_IS(nodep, CStmt)
           || VN_IS(nodep, AssignDly) || VN_IS(nodep, SysFuncAsTask) || VN_IS(nodep, Time)
           || VN_IS(nodep, Assert) || VN_IS(nodep, CoverInc) || VN_IS(nodep, CoverToggle)
           || VN_IS(nodep, FireEvent);
}

// AstNeq is only emitted for packed integral values. Anything else is left
// unguarded rather than compared incorrectly.
bool comparableInput(const AstVarScope* vscp) {
    if (!vscp->dtypep()) return false;
    const AstNodeDType* const dtp = vscp->dtypep()->skipRefp();
    if (!dtp || !dtp->isIntegralOrPacked()) return false;
    if (vscp->varp()->isDouble() || vscp->varp()->isString()) return false;
    return vscp->width() > 0;
}

// Inlined names still carry the cell: "t__DOT__u0__DOT__q". The instance is
// the path without the final component. Internal temps (__V...) are not
// instances, and a bare top-module net ("t__DOT__side") is not one either.
string instanceOfName(const string& name) {
    if (name.rfind("__V", 0) == 0) return {};
    const string::size_type pos = name.rfind("__DOT__");
    if (pos == string::npos || pos == 0) return {};
    return name.substr(0, pos);
}

// Parent nets and the cell share a combo statement. It belongs to the
// deepest cell when every other id is a path prefix of that cell. Sibling
// cells in one statement stay shared. The top module id has no dot.
string statementInstance(const std::unordered_set<string>& ids) {
    string best;
    for (const string& id : ids) {
        if (id.size() > best.size()) best = id;
    }
    if (best.empty() || best.find("__DOT__") == string::npos) return {};
    for (const string& id : ids) {
        if (id == best) continue;
        if (best.rfind(id + "__DOT__", 0) != 0) return {};
    }
    return best;
}

AstCFunc* enclosingFunc(AstNode* nodep) {
    AstNode* bp = nodep;
    while (bp) {
        if (AstCFunc* const funcp = VN_CAST(bp, CFunc)) return funcp;
        while (bp->backp() && bp->backp()->nextp() == bp) bp = bp->backp();
        bp = bp->backp();
    }
    return nullptr;
}

void addList(AstNode*& headp, AstNode* nodep) {
    if (!nodep) return;
    if (!headp) headp = nodep;
    else headp->addNext(nodep);
}

bool externallyMutable(const AstVarScope* vscp) {
    const AstVar* const varp = vscp->varp();
    return varp->isPrimaryIO() || varp->isSigPublic() || varp->isForceable()
           || varp->isWrittenByDpi() || varp->isWrittenBySuspendable()
           || varp->isUsedVirtIface() || varp->isClassMember() || varp->isSc()
           || varp->isFuncLocal() || varp->direction() == VDirection::INOUT;
}

struct BitRange final {
    int m_lsb;
    int m_width;

    void include(const BitRange& other) {
        const int end = std::max(m_lsb + m_width, other.m_lsb + other.m_width);
        m_lsb = std::min(m_lsb, other.m_lsb);
        m_width = end - m_lsb;
    }
    bool overlaps(const BitRange& other) const {
        return m_lsb < other.m_lsb + other.m_width && other.m_lsb < m_lsb + m_width;
    }
    static bool fixedSelect(const AstSel* selp) {
        const AstConst* const lsbp = VN_CAST(selp->lsbp(), Const);
        const AstConst* const widthp = VN_CAST(selp->widthp(), Const);
        if (!lsbp || !widthp || lsbp->num().isFourState() || widthp->num().isFourState()) {
            return false;
        }
        const int lsb = selp->lsbConst();
        const int width = selp->widthConst();
        const int fromWidth = selp->fromp()->width();
        return lsb >= 0 && width > 0 && width <= fromWidth && lsb <= fromWidth - width;
    }
    static BitRange of(const AstVarRef* refp) {
        const BitRange full{0, refp->varp()->width()};
        BitRange result = full;
        const AstNode* exprp = refp;
        while (true) {
            const AstNode* parentp = exprp;
            while (parentp->backp() && parentp->backp()->nextp() == parentp) {
                parentp = parentp->backp();
            }
            const AstSel* const selp = VN_CAST(parentp->backp(), Sel);
            if (!selp || selp->fromp() != exprp) return result;
            if (!fixedSelect(selp)) return full;
            result.m_lsb += selp->lsbConst();
            result.m_width = selp->widthConst();
            exprp = selp;
        }
    }
};

struct WriteIndex final {
    struct Writer final {
        AstNodeAssign* m_assignp;
        BitRange m_range;
    };
    std::unordered_map<AstVarScope*, std::vector<Writer>> m_writers;
    std::vector<AstNodeAssign*> m_assigns;
    std::unordered_set<AstVarScope*> m_untracked;
    std::unordered_map<AstNodeAssign*, std::vector<AstVarScope*>> m_invalidations;

    explicit WriteIndex(AstNetlist* netlistp) {
        std::unordered_set<const AstVarRef*> covered;
        netlistp->foreach([&](AstNodeAssign* assignp) {
            m_assigns.push_back(assignp);
            assignp->lhsp()->foreach([&](AstVarRef* refp) {
                if (!refp->varScopep() || !refp->access().isWriteOrRW()) return;
                covered.insert(refp);
                auto& writers = m_writers[refp->varScopep()];
                if (writers.empty() || writers.back().m_assignp != assignp) {
                    writers.push_back({assignp, BitRange::of(refp)});
                } else {
                    writers.back().m_range.include(BitRange::of(refp));
                }
            });
        });
        netlistp->foreach([&](AstVarRef* refp) {
            if (refp->varScopep() && refp->access().isWriteOrRW() && !covered.count(refp)) {
                m_untracked.insert(refp->varScopep());
            }
        });
        // Hierarchical probes need no case of their own: V3LinkDot rewrites every
        // AstVarXRef into a scoped AstVarRef at scope creation, so a probe into a
        // cached scope is an ordinary read of an indexed variable here.
        // Opaque C text (DPI marshalling, $c) may touch a variable it names as a
        // node without an assignment the index can see. Every variable referenced
        // under such a node is untracked; a text-only mention of a model variable
        // by name does not occur outside the threaded/timing/trace paths, which are
        // refused or read-only.
        const auto untrackUnder = [&](AstNode* nodep) {
            nodep->foreach([&](AstNodeVarRef* refp) {
                if (refp->varScopep() && m_untracked.insert(refp->varScopep()).second) {
                    V3Stats::addStatSum("Optimizations, Clock skip opaque-text variables", 1);
                }
            });
        };
        netlistp->foreach([&](AstCStmt* nodep) { untrackUnder(nodep); });
        netlistp->foreach([&](AstCExpr* nodep) { untrackUnder(nodep); });
        netlistp->foreach([&](AstUCFunc* nodep) { untrackUnder(nodep); });
    }

    bool tracked(AstVarScope* vscp) const {
        return !externallyMutable(vscp) && !m_untracked.count(vscp);
    }

    void subscribe(AstVarScope* vscp, AstVarScope* validp, const BitRange& range,
                   const std::unordered_set<AstNodeAssign*>& own) {
        const auto it = m_writers.find(vscp);
        if (it == m_writers.end()) return;
        for (const Writer& writer : it->second) {
            if (own.count(writer.m_assignp)) continue;
            if (!range.overlaps(writer.m_range)) {
                V3Stats::addStatSum("Optimizations, Clock skip disjoint subscriptions", 1);
                continue;
            }
            auto& flags = m_invalidations[writer.m_assignp];
            if (std::find(flags.begin(), flags.end(), validp) == flags.end()) flags.push_back(validp);
        }
    }

    void emit() {
        unsigned seq = 0;
        for (AstNodeAssign* const assignp : m_assigns) {
            const auto it = m_invalidations.find(assignp);
            if (it == m_invalidations.end()) continue;
            const auto& entry = *it;
            AstNode* updatesp = nullptr;
            FileLine* const flp = entry.first->fileline();
            for (AstVarScope* const flagp : entry.second) {
                addList(updatesp, new AstAssign{flp, new AstVarRef{flp, flagp, VAccess::WRITE},
                                               new AstConst{flp, AstConst::BitFalse{}}});
                V3Stats::addStatSum("Optimizations, Clock skip invalidation edges", 1);
            }
            AstNodeExpr* const lhsp = entry.first->lhsp();
            AstNodeExpr* basep = lhsp;
            bool fixed = true;
            while (AstSel* const selp = VN_CAST(basep, Sel)) {
                fixed &= BitRange::fixedSelect(selp);
                basep = selp->fromp();
            }
            AstVarRef* const refp = VN_CAST(basep, VarRef);
            AstCFunc* const funcp = enclosingFunc(entry.first);
            if (fixed && refp && funcp && funcp->scopep() && lhsp->width() <= VL_QUADSIZE
                && comparableInput(refp->varScopep())
                && BitRange::of(refp).m_width == lhsp->width()) {
                const auto readLhs = [&]() {
                    AstNodeExpr* const resultp = lhsp->cloneTree(false);
                    resultp->foreach([](AstVarRef* refp) { refp->access(VAccess::READ); });
                    return resultp;
                };
                AstVarScope* const oldp = funcp->scopep()->createTemp(
                    "__Vclkskip_old" + cvtToStr(seq++), lhsp->dtypep());
                oldp->trace(false);
                oldp->varp()->trace(false);
                entry.first->addHereThisAsNext(new AstAssign{
                    flp, new AstVarRef{flp, oldp, VAccess::WRITE}, readLhs()});
                entry.first->addNextHere(new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, oldp, VAccess::READ}, readLhs()}, updatesp});
                V3Stats::addStatSum("Optimizations, Clock skip change-filtered stores", 1);
            } else {
                entry.first->addHereThisAsNext(updatesp);
            }
        }
    }
};

struct InstGroup final {
    std::vector<AstNode*> m_stmts;
    std::vector<AstVarScope*> m_reads;
    std::unordered_set<AstVarScope*> m_readSet;
    std::unordered_set<AstVarScope*> m_writes;
    std::unordered_set<AstVarScope*> m_defined;
    std::unordered_map<AstVarScope*, BitRange> m_readRanges;
    std::unordered_map<AstVarScope*, BitRange> m_writeRanges;
    bool m_refuse = false;
    string m_why;
    static void noteRange(std::unordered_map<AstVarScope*, BitRange>& ranges,
                          const AstVarRef* refp) {
        const BitRange range = BitRange::of(refp);
        const auto inserted = ranges.emplace(refp->varScopep(), range);
        if (!inserted.second) inserted.first->second.include(range);
    }
    void noteRead(const AstVarRef* refp) {
        AstVarScope* const vscp = refp->varScopep();
        if (m_defined.count(vscp)) return;
        if (m_readSet.insert(vscp).second) m_reads.push_back(vscp);
        noteRange(m_readRanges, refp);
    }
    void noteWrite(const AstVarRef* refp) {
        m_writes.insert(refp->varScopep());
        noteRange(m_writeRanges, refp);
    }
    void noteDefinition(AstNode* stmtp) {
        if (VN_IS(stmtp, Assign) || VN_IS(stmtp, AssignW)) {
            const AstNodeAssign* const assignp = VN_AS(stmtp, NodeAssign);
            if (const AstVarRef* const refp = VN_CAST(assignp->lhsp(), VarRef)) {
                m_defined.insert(refp->varScopep());
            }
        }
    }
};

AstNodeExpr* differCond(FileLine* flp, AstVarScope* initedp, const std::vector<AstVarScope*>& inputs,
                        const std::vector<AstVarScope*>& shadows) {
    AstNodeExpr* condp = new AstLogNot{flp, new AstVarRef{flp, initedp, VAccess::READ}};
    for (size_t i = 0; i < inputs.size(); ++i) {
        AstNodeExpr* const neqp = new AstNeq{flp, new AstVarRef{flp, inputs[i], VAccess::READ},
                                             new AstVarRef{flp, shadows[i], VAccess::READ}};
        condp = new AstLogOr{flp, condp, neqp};
    }
    return condp;
}

AstNode* sampleBody(FileLine* flp, AstVarScope* initedp, const std::vector<AstVarScope*>& inputs,
                    const std::vector<AstVarScope*>& shadows) {
    AstNode* bodyp = new AstAssign{flp, new AstVarRef{flp, initedp, VAccess::WRITE},
                                   new AstConst{flp, AstConst::BitTrue{}}};
    for (size_t i = 0; i < inputs.size(); ++i) {
        bodyp->addNext(new AstAssign{flp, new AstVarRef{flp, shadows[i], VAccess::WRITE},
                                     new AstVarRef{flp, inputs[i], VAccess::READ}});
    }
    return bodyp;
}

}  // namespace

void V3ClkSkip::clkSkipAll(AstNetlist* netlistp) {
    UINFO(4, __FUNCTION__ << ": " << endl);

    std::vector<AstCFunc*> funcs;
    std::unordered_map<const AstCFunc*, std::vector<AstCCall*>> callsOf;
    netlistp->foreach([&](AstCFunc* funcp) { funcs.push_back(funcp); });
    netlistp->foreach([&](AstCCall* callp) {
        if (callp->funcp()) callsOf[callp->funcp()].push_back(callp);
    });

    // Model-wide refusals, each named in the stats so a real-model build says
    // which one fired. Threads and timing need an ordering proof this pass does
    // not carry. Opaque C text and hierarchical references are handled per
    // variable by the write index below, not by refusing the model.
    const char* unsupported = nullptr;
    if (v3Global.opt.threads() > 1) {
        unsupported = "threads";
    } else if (v3Global.usesTiming()) {
        unsupported = "timing";
    }
    if (unsupported) {
        V3Stats::addStat("Optimizations, Clock skip unsupported model", 1);
        V3Stats::addStat(string{"Optimizations, Clock skip unsupported model ("} + unsupported + ")", 1);
        return;
    }
    AstCFunc* initp = nullptr;
    for (AstCFunc* const funcp : funcs) {
        if (funcp->name() == "_eval_static") initp = funcp;
    }
    if (!initp) return;
    WriteIndex writes{netlistp};
    const auto arm = [&](AstVarScope* validp, const InstGroup& inst) {
        validp->trace(false);
        validp->varp()->trace(false);
        validp->varp()->noSubst(true);
        initp->addInitsp(new AstAssign{validp->fileline(),
                                     new AstVarRef{validp->fileline(), validp, VAccess::WRITE},
                                     new AstConst{validp->fileline(), AstConst::BitFalse{}}});
        std::unordered_set<AstNodeAssign*> own;
        for (AstNode* const stmtp : inst.m_stmts) {
            stmtp->foreach([&](AstNodeAssign* assignp) { own.insert(assignp); });
        }
        for (AstVarScope* const vscp : inst.m_reads) {
            if (writes.tracked(vscp)) {
                writes.subscribe(vscp, validp, inst.m_readRanges.at(vscp), own);
            }
        }
        for (AstVarScope* const vscp : inst.m_writes) {
            writes.subscribe(vscp, validp, inst.m_writeRanges.at(vscp), own);
        }
    };
    std::unordered_set<string> counted;
    int seq = 0;

    for (AstCFunc* const funcp : funcs) {
        if (!funcp->scopep() || !funcp->stmtsp() || !guardFuncName(funcp->name())) continue;
        // Inlined logic lives in the top scope, mixed across instances.
        // A non-top function is already one instance; its call is guarded.
        const bool splitInstances = funcp->scopep()->isTop();
        if (!splitInstances && (funcp->initsp() || funcp->finalsp() || funcp->argsp()
                                || !funcp->argTypes().empty())) continue;

        std::vector<AstNode*> stmts;
        for (AstNode* stmtp = funcp->stmtsp(); stmtp; stmtp = stmtp->nextp()) stmts.push_back(stmtp);

        std::vector<string> order;
        std::unordered_map<string, InstGroup> groups;
        string previousId;
        string currentKey;
        unsigned run = 0;
        const auto groupOf = [&](const string& id) -> InstGroup& {
            const auto inserted = groups.emplace(id, InstGroup{});
            if (inserted.second) order.push_back(id);
            return inserted.first->second;
        };

        for (AstNode* const stmtp : stmts) {
            bool impure = false;
            stmtp->foreach([&](const AstNode* nodep) {
                if (impureNode(nodep)) impure = true;
            });
            std::vector<AstVarRef*> refs;
            stmtp->foreach([&](AstVarRef* refp) { refs.push_back(refp); });

            std::unordered_set<string> ids;
            bool unscoped = false;
            for (const AstVarRef* const refp : refs) {
                if (!refp->varScopep()) {
                    unscoped = true;
                    continue;
                }
                if (!splitInstances) continue;
                const string id = instanceOfName(refp->varp()->name());
                if (!id.empty()) ids.insert(id);
            }

            if (!splitInstances) {
                InstGroup& inst = groupOf(funcp->scopep()->name());
                inst.m_stmts.push_back(stmtp);
                if (impure || unscoped) {
                    inst.m_refuse = true;
                    inst.m_why = impure ? "impure combo" : "unscoped reference";
                }
                for (AstVarRef* const refp : refs) {
                    if (!refp->varScopep()) continue;
                    if (refp->access().isWriteOrRW()) inst.noteWrite(refp);
                    if (refp->access().isReadOrRW()) inst.noteRead(refp);
                }
                inst.noteDefinition(stmtp);
                continue;
            }

            const string id = statementInstance(ids);
            if (impure || unscoped || id.empty()) {
                previousId.clear();
                continue;
            }

            if (id != previousId) {
                currentKey = id + "#" + cvtToStr(run++);
                previousId = id;
            }
            InstGroup& inst = groupOf(currentKey);
            inst.m_stmts.push_back(stmtp);
            for (AstVarRef* const refp : refs) {
                if (refp->access().isWriteOrRW()) inst.noteWrite(refp);
                if (refp->access().isReadOrRW()) inst.noteRead(refp);
            }
            inst.noteDefinition(stmtp);
        }

        struct Ready final {
            string m_id;
            std::vector<AstNode*> m_stmts;
            std::vector<AstVarScope*> m_inputs;
        };
        std::vector<Ready> ready;
        for (const string& id : order) {
            InstGroup& inst = groups[id];
            if (splitInstances && inst.m_stmts.empty()) continue;
            if (inst.m_refuse) {
                UINFO(4, "ClkSkip refuse " << id << ": " << inst.m_why << endl);
                continue;
            }
            Ready item;
            item.m_id = id;
            item.m_stmts = inst.m_stmts;
            int bits = 0;
            bool refuse = inst.m_writes.empty() || inst.m_reads.size() > kMaxInputs;
            for (AstVarScope* const vscp : inst.m_writes) {
                if (!writes.tracked(vscp) || !comparableInput(vscp)) refuse = true;
            }
            for (AstVarScope* const vscp : inst.m_reads) {
                if (inst.m_writes.count(vscp) || vscp->varp()->isFuncLocal()) {
                    refuse = true;
                    UINFO(4, "ClkSkip refuse " << id << ": feedback or local input" << endl);
                    break;
                }
                if (vscp->varp()->isParam()) continue;
                if (!comparableInput(vscp)) {
                    refuse = true;
                    UINFO(4, "ClkSkip refuse " << id << ": non-integral input" << endl);
                    break;
                }
                if (writes.tracked(vscp)) continue;
                item.m_inputs.push_back(vscp);
                bits += vscp->width();
                if (item.m_inputs.size() > kMaxInputs || bits > kMaxBits) {
                    refuse = true;
                    UINFO(4, "ClkSkip refuse " << id << ": compare too wide" << endl);
                    break;
                }
            }
            if (refuse) continue;
            ready.push_back(std::move(item));
        }
        if (ready.empty()) continue;

        FileLine* const flp = funcp->fileline();
        AstScope* const scopep = funcp->scopep();

        if (!splitInstances) {
            // One function, one instance. Gate the call, not each statement,
            // so every statement still runs when the instance is live.
            const auto found = callsOf.find(funcp);
            if (found == callsOf.end()) continue;
            std::vector<AstStmtExpr*> sites;
            for (AstCCall* const callp : found->second) {
                AstStmtExpr* const stmtp = VN_CAST(callp->backp(), StmtExpr);
                if (!stmtp || stmtp->exprp() != callp) continue;
                if (enclosingFunc(stmtp) == funcp) continue;
                sites.push_back(stmtp);
            }
            if (sites.empty()) continue;
            const int idNum = seq++;
            AstVarScope* const initedp = scopep->createTemp("__Vclkskip" + cvtToStr(idNum) + "_i", 1);
            arm(initedp, groups.at(ready[0].m_id));
            std::vector<AstVarScope*> shadows;
            for (size_t i = 0; i < ready[0].m_inputs.size(); ++i) {
                shadows.push_back(scopep->createTempLike(
                    "__Vclkskip" + cvtToStr(idNum) + "_s" + cvtToStr(i), ready[0].m_inputs[i]));
            }
            bool wrapped = false;
            for (AstStmtExpr* const stmtp : sites) {
                AstNodeExpr* const condp = differCond(flp, initedp, ready[0].m_inputs, shadows);
                AstIf* const ifp = new AstIf{stmtp->fileline(), condp};
                ifp->addThensp(sampleBody(flp, initedp, ready[0].m_inputs, shadows));
                stmtp->replaceWith(ifp);
                ifp->addThensp(stmtp);
                wrapped = true;
            }
            if (wrapped) {
                counted.insert(ready[0].m_id);
                UINFO(4, "ClkSkip guard scope " << ready[0].m_id
                                                << " inputs=" << ready[0].m_inputs.size() << endl);
            }
            continue;
        }

        for (const Ready& item : ready) {
            const int idNum = seq++;
            AstVarScope* const initedp = scopep->createTemp("__Vclkskip" + cvtToStr(idNum) + "_i", 1);
            arm(initedp, groups.at(item.m_id));
            std::vector<AstVarScope*> shadows;
            for (size_t i = 0; i < item.m_inputs.size(); ++i) {
                shadows.push_back(scopep->createTempLike(
                    "__Vclkskip" + cvtToStr(idNum) + "_s" + cvtToStr(i), item.m_inputs[i]));
            }
            AstIf* const ifp = new AstIf{flp, differCond(flp, initedp, item.m_inputs, shadows)};
            ifp->addThensp(sampleBody(flp, initedp, item.m_inputs, shadows));
            item.m_stmts.front()->replaceWith(ifp);
            for (AstNode* const stmtp : item.m_stmts) {
                if (stmtp->backp()) stmtp->unlinkFrBack();
                ifp->addThensp(stmtp);
            }
            counted.insert(item.m_id.substr(0, item.m_id.find('#')));
            V3Stats::addStatSum("Optimizations, Clock skip execution groups", 1);
            V3Stats::addStatSum("Optimizations, Clock skip external compares", item.m_inputs.size());
            UINFO(4, "ClkSkip guard " << item.m_id << " inputs=" << item.m_inputs.size()
                                      << " stmts=" << item.m_stmts.size() << " in " << funcp->name()
                                      << endl);
        }
    }
    writes.emit();

    V3Stats::addStat("Optimizations, Clock skip scopes", counted.size());
    V3Global::dumpCheckGlobalTree("clkskip", 0, dumpTree() >= 3);
}

namespace {

bool impureForSink(const AstNode* nodep) {
    if (!nodep->isPure() || nodep->isTimingControl()) return true;
    if (VN_IS(nodep, NodeStmt) && !VN_IS(nodep, Assign) && !VN_IS(nodep, AssignW)
        && !VN_IS(nodep, If) && !VN_IS(nodep, Comment) && !VN_IS(nodep, CReset)
        && !VN_IS(nodep, JumpBlock) && !VN_IS(nodep, JumpLabel) && !VN_IS(nodep, JumpGo)) {
        return true;
    }
    return VN_IS(nodep, CExpr) || VN_IS(nodep, CCall) || VN_IS(nodep, CMethodHard)
           || VN_IS(nodep, CMethodCall) || VN_IS(nodep, CNew) || VN_IS(nodep, UCFunc)
           || VN_IS(nodep, FuncRef) || VN_IS(nodep, TaskRef) || VN_IS(nodep, VarXRef)
           || VN_IS(nodep, Display) || VN_IS(nodep, Finish) || VN_IS(nodep, Stop)
           || VN_IS(nodep, MonitorOff) || VN_IS(nodep, FOpen) || VN_IS(nodep, FClose)
           || VN_IS(nodep, ReadMem) || VN_IS(nodep, WriteMem) || VN_IS(nodep, Rand)
           || VN_IS(nodep, CStmt) || VN_IS(nodep, AssignDly) || VN_IS(nodep, SysFuncAsTask)
           || VN_IS(nodep, Time) || VN_IS(nodep, Assert) || VN_IS(nodep, CoverInc)
           || VN_IS(nodep, CoverToggle) || VN_IS(nodep, FireEvent) || VN_IS(nodep, Sampled);
}

bool parseTriggerCond(AstNodeExpr* condp, AstVarScope*& trigVscp, std::set<uint32_t>& bits) {
    if (AstOr* const orp = VN_CAST(condp, Or)) {
        return parseTriggerCond(orp->lhsp(), trigVscp, bits)
               && parseTriggerCond(orp->rhsp(), trigVscp, bits);
    }
    if (AstLogOr* const lorp = VN_CAST(condp, LogOr)) {
        return parseTriggerCond(lorp->lhsp(), trigVscp, bits)
               && parseTriggerCond(lorp->rhsp(), trigVscp, bits);
    }
    AstCMethodHard* const callp = VN_CAST(condp, CMethodHard);
    if (!callp) return false;
    AstVarRef* const refp = VN_CAST(callp->fromp(), VarRef);
    if (!refp || !refp->varScopep()) return false;
    const AstBasicDType* const basicp = refp->varScopep()->dtypep()->basicp();
    if (!basicp || !basicp->isTriggerVec()) return false;
    if (!trigVscp) {
        trigVscp = refp->varScopep();
    } else if (trigVscp != refp->varScopep()) {
        return false;
    }
    if (callp->name() == "at") {
        AstConst* const idxp = VN_CAST(callp->pinsp(), Const);
        if (!idxp || idxp->nextp() || idxp->num().isFourState()) return false;
        bits.insert(idxp->toUInt());
        return true;
    }
    if (callp->name() == "wordAny") {
        AstConst* const wordp = VN_CAST(callp->pinsp(), Const);
        AstConst* const maskp = wordp ? VN_CAST(wordp->nextp(), Const) : nullptr;
        if (!wordp || !maskp || maskp->nextp() || wordp->num().isFourState()
            || maskp->num().isFourState()) {
            return false;
        }
        const uint32_t base = wordp->toUInt() * 64U;
        uint64_t mask = maskp->toUQuad();
        if (!mask) return false;
        while (mask) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(mask));
            bits.insert(base + bit);
            mask &= (mask - 1ULL);
        }
        return true;
    }
    return false;
}

AstNodeExpr* buildTriggerCond(FileLine* flp, AstVarScope* trigVscp,
                              const std::set<uint32_t>& bits) {
    std::map<uint32_t, uint64_t> words;
    for (const uint32_t idx : bits) words[idx / 64U] |= (uint64_t{1} << (idx % 64U));
    AstNodeExpr* eqnp = nullptr;
    for (const auto& entry : words) {
        const uint32_t word = entry.first;
        uint64_t mask = entry.second;
        if (v3Global.opt.fTriggerWords() && __builtin_popcountll(mask) > 1) {
            AstConst* const wp = new AstConst{flp, word};
            wp->addNext(new AstConst{flp, AstConst::Unsized64{}, mask});
            AstCMethodHard* const testp = new AstCMethodHard{
                flp, new AstVarRef{flp, trigVscp, VAccess::READ}, "wordAny", wp};
            testp->dtypeSetBit();
            testp->pure(true);
            eqnp = eqnp ? static_cast<AstNodeExpr*>(new AstOr{flp, eqnp, testp}) : testp;
        } else {
            while (mask) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(mask));
                const uint32_t idx = word * 64U + bit;
                AstCMethodHard* const testp = new AstCMethodHard{
                    flp, new AstVarRef{flp, trigVscp, VAccess::READ}, "at",
                    new AstConst{flp, idx}};
                testp->dtypeSetBit();
                testp->pure(true);
                eqnp = eqnp ? static_cast<AstNodeExpr*>(new AstOr{flp, eqnp, testp}) : testp;
                mask &= (mask - 1ULL);
            }
        }
    }
    return eqnp;
}

struct NbaEntry final {
    AstIf* m_ifp = nullptr;
    AstStmtExpr* m_stmtp = nullptr;
    AstCCall* m_callp = nullptr;
    AstCFunc* m_calleep = nullptr;
    std::set<uint32_t> m_triggers;
    size_t m_order = 0;
    bool m_candidate = false;
    bool m_pinned = true;
    std::vector<AstVarScope*> m_reads;
    std::vector<AstVarScope*> m_writes;
    std::set<uint32_t> m_sinks;
};

void collectNbaEntries(AstNode* stmtsp, std::vector<NbaEntry>& entries,
                       std::unordered_set<const AstCFunc*>& dispatchFuncs,
                       std::unordered_set<const AstCFunc*>& leafFuncs,
                       std::unordered_set<AstVarScope*>& pinnedVars,
                       AstVarScope*& nbaTrigVscp) {
    for (AstNode* nodep = stmtsp; nodep; nodep = nodep->nextp()) {
        if (AstExecGraph* const graphp = VN_CAST(nodep, ExecGraph)) {
            // Walk MTasks in deterministic topological order (Kahn's algorithm,
            // tie-broken by ExecMTask::id()).
            std::unordered_map<const ExecMTask*, uint32_t> indeg;
            std::unordered_map<uint32_t, const ExecMTask*> byId;
            for (const V3GraphVertex* vxp = graphp->depGraphp()->verticesBeginp(); vxp;
                 vxp = vxp->verticesNextp()) {
                const auto* const mtp = dynamic_cast<const ExecMTask*>(vxp);
                if (!mtp) continue;
                uint32_t d = 0;
                for (const V3GraphEdge* ep = mtp->inBeginp(); ep; ep = ep->inNextp()) ++d;
                indeg[mtp] = d;
                byId[mtp->id()] = mtp;
            }
            std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>> ready;
            for (const auto& kv : indeg) {
                if (kv.second == 0) ready.push(kv.first->id());
            }
            while (!ready.empty()) {
                const ExecMTask* const mtp = byId.at(ready.top());
                ready.pop();
                if (mtp->bodyp()) {
                    collectNbaEntries(mtp->bodyp()->stmtsp(), entries, dispatchFuncs, leafFuncs,
                                      pinnedVars, nbaTrigVscp);
                }
                for (const V3GraphEdge* ep = mtp->outBeginp(); ep; ep = ep->outNextp()) {
                    const auto* const nxtp = dynamic_cast<const ExecMTask*>(ep->top());
                    if (!nxtp) continue;
                    if (--indeg[nxtp] == 0) ready.push(nxtp->id());
                }
            }
            continue;
        }
        if (AstStmtExpr* const stmtp = VN_CAST(nodep, StmtExpr)) {
            AstCCall* const callp = VN_CAST(stmtp->exprp(), CCall);
            if (callp && callp->funcp() && callp->funcp()->name().rfind("_eval_nba__", 0) == 0) {
                dispatchFuncs.insert(callp->funcp());
                collectNbaEntries(callp->funcp()->stmtsp(), entries, dispatchFuncs, leafFuncs,
                                  pinnedVars, nbaTrigVscp);
                continue;
            }
        }
        if (AstIf* const ifp = VN_CAST(nodep, If)) {
            std::set<uint32_t> trigs;
            if (!ifp->elsesp() && parseTriggerCond(ifp->condp(), nbaTrigVscp, trigs)
                && !trigs.empty()) {
                for (AstNode* sp = ifp->thensp(); sp; sp = sp->nextp()) {
                    AstStmtExpr* const sep = VN_CAST(sp, StmtExpr);
                    AstCCall* const callp = sep ? VN_CAST(sep->exprp(), CCall) : nullptr;
                    if (callp && callp->funcp()) {
                        NbaEntry e;
                        e.m_ifp = ifp;
                        e.m_stmtp = sep;
                        e.m_callp = callp;
                        e.m_calleep = callp->funcp();
                        e.m_triggers = trigs;
                        e.m_order = entries.size();
                        leafFuncs.insert(e.m_calleep);
                        entries.push_back(std::move(e));
                    } else {
                        // Inline statement inside triggered NBA block: record as non-candidate
                        // reader/writer at trigger set `trigs` (writes pinned, reads sinked).
                        NbaEntry e;
                        e.m_ifp = ifp;
                        e.m_triggers = trigs;
                        e.m_order = entries.size();
                        sp->foreach([&](AstVarRef* refp) {
                            AstVarScope* const vscp = refp->varScopep();
                            if (!vscp || vscp->varp()->isFuncLocal()) return;
                            if (refp->access().isWriteOrRW()) pinnedVars.insert(vscp);
                            if (refp->access().isReadOrRW()) e.m_reads.push_back(vscp);
                        });
                        entries.push_back(std::move(e));
                    }
                }
                continue;
            }
        }
        // Any other unguarded statement inside _eval_nba pins all referenced variables.
        nodep->foreach([&](AstNodeVarRef* refp) {
            if (refp->varScopep()) pinnedVars.insert(refp->varScopep());
        });
    }
}

bool setIntersects(const std::set<uint32_t>& a, const std::set<uint32_t>& b) {
    auto ia = a.begin();
    auto ib = b.begin();
    while (ia != a.end() && ib != b.end()) {
        if (*ia == *ib) return true;
        if (*ia < *ib) ++ia;
        else ++ib;
    }
    return false;
}

std::set<uint32_t> setIntersection(const std::set<uint32_t>& a, const std::set<uint32_t>& b) {
    std::set<uint32_t> out;
    auto ia = a.begin();
    auto ib = b.begin();
    while (ia != a.end() && ib != b.end()) {
        if (*ia == *ib) {
            out.insert(*ia);
            ++ia;
            ++ib;
        } else if (*ia < *ib) {
            ++ia;
        } else {
            ++ib;
        }
    }
    return out;
}

}  // namespace

void V3ClkSkip::clkSkipSinkAll(AstNetlist* netlistp) {
    UINFO(4, __FUNCTION__ << ": " << endl);

    if (v3Global.usesTiming()) {
        V3Stats::addStat("Optimizations, Clock skip sink unsupported model (timing)", 1);
        return;
    }

    AstCFunc* const evalp = netlistp->evalp();
    AstCFunc* const evalNbap = netlistp->evalNbap();
    if (!evalp || !evalNbap) return;

    AstCFunc* staticInitp = nullptr;
    std::vector<AstCFunc*> allFuncs;
    std::unordered_map<const AstCFunc*, size_t> callCount;
    netlistp->foreach([&](AstCFunc* funcp) {
        allFuncs.push_back(funcp);
        if (funcp->name() == "_eval_static") staticInitp = funcp;
    });
    netlistp->foreach([&](AstCCall* callp) {
        if (callp->funcp()) ++callCount[callp->funcp()];
    });
    if (!staticInitp) return;

    // Locate the unique call to _eval_nba inside _eval.
    std::vector<AstStmtExpr*> nbaCallsInEval;
    evalp->foreach([&](AstCCall* callp) {
        if (callp->funcp() != evalNbap) return;
        if (AstStmtExpr* const sep = VN_CAST(callp->backp(), StmtExpr)) {
            if (sep->exprp() == callp) nbaCallsInEval.push_back(sep);
        }
    });
    if (nbaCallsInEval.size() != 1) return;
    AstStmtExpr* const nbaCallStmtp = nbaCallsInEval.front();

    // 1. Collect all NBA entries in deterministic topological order.
    std::vector<NbaEntry> entries;
    std::unordered_set<const AstCFunc*> nbaDispatchFuncs{evalNbap};
    std::unordered_set<const AstCFunc*> nbaLeafFuncs;
    std::unordered_set<AstVarScope*> pinnedVars;
    AstVarScope* nbaTrigVscp = nullptr;
    collectNbaEntries(evalNbap->stmtsp(), entries, nbaDispatchFuncs, nbaLeafFuncs, pinnedVars,
                      nbaTrigVscp);
    if (!nbaTrigVscp || entries.empty()) return;

    // 2. Pin variables observed outside _eval_nba during simulation.
    //    Ignore time-0 only / debug-dump roots (_eval_static, _eval_initial,
    //    _eval_settle, _eval_stl, _eval_triggers__stl, _ctor_var_reset, _dump_triggers__).
    const auto isInitOrSettleRoot = [](const AstCFunc* funcp) {
        const string& n = funcp->name();
        return n == "_eval_static" || n == "_eval_initial" || n == "_eval_settle"
               || n == "_eval_stl" || n == "_eval_triggers__stl" || n == "_ctor_var_reset"
               || n.rfind("_dump_triggers__", 0) == 0 || n.rfind("_stl_", 0) == 0
               || n.rfind("_eval_initial__", 0) == 0 || n.rfind("_eval_static__", 0) == 0
               || n.rfind("_ctor_var_reset", 0) == 0;
    };
    std::unordered_set<const AstCFunc*> nonNbaLiveFuncs;
    std::vector<const AstCFunc*> work;
    const auto enqueueLive = [&](const AstCFunc* fp) {
        if (!fp || nbaDispatchFuncs.count(fp) || nbaLeafFuncs.count(fp)) return;
        if (nonNbaLiveFuncs.insert(fp).second) work.push_back(fp);
    };
    enqueueLive(evalp);
    for (const AstCFunc* const fp : allFuncs) {
        if (fp == evalNbap || isInitOrSettleRoot(fp)) continue;
        if (fp->entryPoint() || fp->dpiExportImpl() || fp->dpiExportDispatcher()
            || fp->name() == "_eval_final") {
            enqueueLive(fp);
        }
    }
    while (!work.empty()) {
        const AstCFunc* const fp = work.back();
        work.pop_back();
        const_cast<AstCFunc*>(fp)->foreach([&](AstNode* nodep) {
            if (AstCCall* const callp = VN_CAST(nodep, CCall)) {
                if (callp->funcp() && callp->funcp() != evalNbap) enqueueLive(callp->funcp());
            } else if (AstNodeVarRef* const refp = VN_CAST(nodep, NodeVarRef)) {
                if (refp->varScopep() && !refp->varScopep()->varp()->isFuncLocal()) {
                    pinnedVars.insert(refp->varScopep());
                }
            }
        });
    }
    // Pin any variable touched by opaque C text, external mutability, latches, or tracing.
    const auto pinOpaque = [&](AstNode* nodep) {
        nodep->foreach([&](AstNodeVarRef* refp) {
            if (refp->varScopep()) pinnedVars.insert(refp->varScopep());
        });
    };
    netlistp->foreach([&](AstCStmt* nodep) { pinOpaque(nodep); });
    netlistp->foreach([&](AstCExpr* nodep) { pinOpaque(nodep); });
    netlistp->foreach([&](AstUCFunc* nodep) { pinOpaque(nodep); });
    netlistp->foreach([&](AstVarScope* vscp) {
        const AstVar* const varp = vscp->varp();
        if (externallyMutable(vscp) || varp->isLatched()
            || (v3Global.opt.trace() && (vscp->isTrace() || varp->isTrace()))) {
            pinnedVars.insert(vscp);
        }
    });

    // 3. Classify each NBA entry and collect read/write sets.
    std::unordered_map<AstVarScope*, std::vector<size_t>> candWriters;
    for (size_t idx = 0; idx < entries.size(); ++idx) {
        NbaEntry& e = entries[idx];
        if (!e.m_calleep) continue;
        AstCFunc* const fp = e.m_calleep;
        bool pure = fp->name().find("_nba_comb__") != string::npos
                    && callCount[fp] == 1 && !fp->argsp() && fp->argTypes().empty()
                    && e.m_triggers.size() >= 2;
        if (pure) {
            fp->foreach([&](const AstNode* nodep) {
                if (nodep != fp && impureForSink(nodep)) pure = false;
            });
        }
        std::unordered_set<AstVarScope*> rset, wset;
        fp->foreach([&](AstVarRef* refp) {
            AstVarScope* const vscp = refp->varScopep();
            if (!vscp) {
                pure = false;
                return;
            }
            if (vscp->varp()->isFuncLocal()) return;
            if (refp->access().isWriteOrRW()) wset.insert(vscp);
            if (refp->access().isReadOrRW()) rset.insert(vscp);
        });
        e.m_reads.assign(rset.begin(), rset.end());
        e.m_writes.assign(wset.begin(), wset.end());
        if (pure && !e.m_writes.empty()) {
            e.m_candidate = true;
            e.m_pinned = false;
            for (AstVarScope* const vscp : e.m_writes) candWriters[vscp].push_back(idx);
        } else {
            e.m_candidate = false;
            e.m_pinned = true;
            for (AstVarScope* const vscp : e.m_writes) pinnedVars.insert(vscp);
        }
    }

    // 4. Backward fixed-point over sink trigger sets.
    std::unordered_map<AstVarScope*, std::set<uint32_t>> varSinks;
    for (const NbaEntry& e : entries) {
        if (!e.m_pinned) continue;
        for (AstVarScope* const vscp : e.m_reads) {
            varSinks[vscp].insert(e.m_triggers.begin(), e.m_triggers.end());
        }
    }

    const auto pinEntry = [&](NbaEntry& e) {
        if (e.m_pinned) return false;
        e.m_pinned = true;
        e.m_sinks.clear();
        for (AstVarScope* const vscp : e.m_writes) pinnedVars.insert(vscp);
        for (AstVarScope* const vscp : e.m_reads) {
            varSinks[vscp].insert(e.m_triggers.begin(), e.m_triggers.end());
        }
        return true;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t idx = 0; idx < entries.size(); ++idx) {
            NbaEntry& e = entries[idx];
            if (e.m_pinned) continue;

            // Check whether any written variable is pinned, and union sinks of all outputs.
            bool anyPinned = false;
            std::set<uint32_t> outSinks;
            for (AstVarScope* const vscp : e.m_writes) {
                if (pinnedVars.count(vscp)) {
                    anyPinned = true;
                    break;
                }
                const auto it = varSinks.find(vscp);
                if (it != varSinks.end()) outSinks.insert(it->second.begin(), it->second.end());
            }
            if (anyPinned) {
                if (pinEntry(e)) changed = true;
                continue;
            }
            if (outSinks.empty()) continue;

            // Effective triggers = intersection of driving triggers and sink triggers.
            // Ensure every deferred producer we read belongs to the exact same group:
            // if a read var is written by another candidate whose sinks contain triggers
            // outside `eff`, absorb them (or pin if no strict subset remains).
            std::set<uint32_t> eff = setIntersection(e.m_triggers, outSinks);
            // Also unify with any co-writers of our outputs or deferred producers of our inputs.
            for (AstVarScope* const r : e.m_reads) {
                if (pinnedVars.count(r)) continue;
                const auto wit = candWriters.find(r);
                if (wit == candWriters.end()) continue;
                for (const size_t widx : wit->second) {
                    if (widx == idx || entries[widx].m_pinned) continue;
                    const auto& ws = entries[widx].m_sinks;
                    if (!ws.empty()) eff.insert(ws.begin(), ws.end());
                }
            }
            eff = setIntersection(e.m_triggers, eff);

            if (eff.empty() || eff.size() >= e.m_triggers.size()) {
                if (pinEntry(e)) changed = true;
                continue;
            }
            if (eff != e.m_sinks) {
                e.m_sinks = std::move(eff);
                for (AstVarScope* const vscp : e.m_reads) {
                    varSinks[vscp].insert(e.m_sinks.begin(), e.m_sinks.end());
                }
                for (AstVarScope* const vscp : e.m_writes) {
                    varSinks[vscp].insert(e.m_sinks.begin(), e.m_sinks.end());
                }
                changed = true;
            }
        }
        // Final consistency: any remaining unpinned entry with empty sinks (dead write)
        // or reading a deferred producer from a mismatched group gets pinned.
        if (!changed) {
            for (size_t idx = 0; idx < entries.size(); ++idx) {
                NbaEntry& e = entries[idx];
                if (e.m_pinned) continue;
                bool bad = e.m_sinks.empty();
                for (AstVarScope* const vscp : e.m_writes) {
                    if (pinnedVars.count(vscp)) bad = true;
                    const auto wit = candWriters.find(vscp);
                    if (wit != candWriters.end()) {
                        for (const size_t widx : wit->second) {
                            if (entries[widx].m_pinned || entries[widx].m_sinks != e.m_sinks) {
                                bad = true;
                            }
                        }
                    }
                }
                for (AstVarScope* const r : e.m_reads) {
                    if (pinnedVars.count(r)) continue;
                    const auto wit = candWriters.find(r);
                    if (wit == candWriters.end()) continue;
                    for (const size_t widx : wit->second) {
                        if (widx == idx) continue;
                        if (!entries[widx].m_pinned && entries[widx].m_sinks != e.m_sinks) {
                            bad = true;
                        }
                    }
                }
                if (bad && pinEntry(e)) changed = true;
            }
        }
    }

    // 5. Group deferred entries by their narrowed sink trigger set K.
    struct SinkGroup final {
        std::set<uint32_t> m_keep;
        std::set<uint32_t> m_dropped;
        std::vector<size_t> m_members;
    };
    std::map<std::set<uint32_t>, size_t> groupIdx;
    std::vector<SinkGroup> groups;
    std::unordered_map<AstStmtExpr*, const std::set<uint32_t>*> narrowedStmt;
    std::unordered_set<AstIf*> modifiedIfs;
    size_t totalDeferred = 0;
    size_t totalDroppedTrigs = 0;

    for (size_t idx = 0; idx < entries.size(); ++idx) {
        const NbaEntry& e = entries[idx];
        if (e.m_pinned || e.m_sinks.empty()) continue;
        auto it = groupIdx.find(e.m_sinks);
        if (it == groupIdx.end()) {
            const size_t gid = groups.size();
            groupIdx.emplace(e.m_sinks, gid);
            SinkGroup g;
            g.m_keep = e.m_sinks;
            groups.push_back(std::move(g));
            it = groupIdx.find(e.m_sinks);
        }
        SinkGroup& g = groups[it->second];
        g.m_members.push_back(idx);
        for (const uint32_t t : e.m_triggers) {
            if (!g.m_keep.count(t)) {
                g.m_dropped.insert(t);
                ++totalDroppedTrigs;
            }
        }
        narrowedStmt[e.m_stmtp] = &e.m_sinks;
        modifiedIfs.insert(e.m_ifp);
        ++totalDeferred;
    }

    if (groups.empty()) return;

    // 6. Rewrite modified AstIf blocks in _eval_nba, preserving exact order.
    for (AstIf* const ifp : modifiedIfs) {
        std::vector<AstNode*> body;
        for (AstNode* sp = ifp->thensp(); sp; sp = sp->nextp()) body.push_back(sp);
        std::vector<std::pair<const std::set<uint32_t>*, std::vector<AstNode*>>> runs;
        for (AstNode* const sp : body) {
            const std::set<uint32_t>* key = nullptr;
            if (AstStmtExpr* const sep = VN_CAST(sp, StmtExpr)) {
                const auto it = narrowedStmt.find(sep);
                if (it != narrowedStmt.end()) key = it->second;
            }
            if (runs.empty() || runs.back().first != key) {
                runs.emplace_back(key, std::vector<AstNode*>{sp});
            } else {
                runs.back().second.push_back(sp);
            }
        }
        if (runs.size() == 1 && runs[0].first != nullptr) {
            AstNodeExpr* const newCondp
                = buildTriggerCond(ifp->fileline(), nbaTrigVscp, *runs[0].first);
            ifp->condp()->replaceWith(newCondp);
            continue;
        }
        AstNode* replacementp = nullptr;
        for (auto& run : runs) {
            AstNodeExpr* const condp
                = run.first ? buildTriggerCond(ifp->fileline(), nbaTrigVscp, *run.first)
                            : ifp->condp()->cloneTree(false);
            AstIf* const newIfp = new AstIf{ifp->fileline(), condp};
            for (AstNode* const sp : run.second) {
                sp->unlinkFrBack();
                newIfp->addThensp(sp);
            }
            addList(replacementp, newIfp);
        }
        ifp->replaceWith(replacementp);
        VL_DO_DANGLING(ifp->deleteTree(), ifp);
    }

    // 7. Emit per-group dirty flag, cold pre-NBA refresh function, and _eval hooks.
    AstScope* const scopeTopp = netlistp->topScopep()->scopep();
    FileLine* const topFlp = netlistp->fileline();

    for (size_t gid = 0; gid < groups.size(); ++gid) {
        const SinkGroup& g = groups[gid];
        AstVarScope* const dirtyp
            = scopeTopp->createTemp("__Vclkskip_sink_d" + cvtToStr(gid), 1);
        dirtyp->trace(false);
        dirtyp->varp()->trace(false);
        dirtyp->varp()->noSubst(true);
        staticInitp->addInitsp(new AstAssign{topFlp, new AstVarRef{topFlp, dirtyp, VAccess::WRITE},
                                             new AstConst{topFlp, AstConst::BitFalse{}}});

        AstCFunc* const refreshp
            = new AstCFunc{topFlp, "_clkskip_sink_refresh__" + cvtToStr(gid), scopeTopp, ""};
        refreshp->dontCombine(true);
        refreshp->isStatic(false);
        refreshp->isLoose(true);
        refreshp->slow(true);  // Cold path: only runs on wake edges after sleep
        refreshp->isConst(false);
        refreshp->declPrivate(true);
        scopeTopp->addBlocksp(refreshp);
        for (const size_t idx : g.m_members) {
            AstCCall* const cp = new AstCCall{topFlp, entries[idx].m_calleep};
            cp->dtypeSetVoid();
            refreshp->addStmtsp(cp->makeStmt());
        }
        refreshp->addStmtsp(new AstAssign{topFlp, new AstVarRef{topFlp, dirtyp, VAccess::WRITE},
                                          new AstConst{topFlp, AstConst::BitFalse{}}});

        // Pre-NBA refresh: if (VL_UNLIKELY(dirtyp && triggered(K))) refresh();
        AstNodeExpr* const wakeCondp = new AstLogAnd{
            topFlp, new AstVarRef{topFlp, dirtyp, VAccess::READ},
            buildTriggerCond(topFlp, nbaTrigVscp, g.m_keep)};
        AstCCall* const refCallp = new AstCCall{topFlp, refreshp};
        refCallp->dtypeSetVoid();
        AstIf* const preIfp = new AstIf{topFlp, wakeCondp, refCallp->makeStmt()};
        preIfp->branchPred(VBranchPred::BP_UNLIKELY);
        nbaCallStmtp->addHereThisAsNext(preIfp);

        // Post-NBA dirty mark: if (!triggered(K) && triggered(D)) dirtyp = 1;
        AstNodeExpr* const sleepCondp = new AstLogAnd{
            topFlp, new AstLogNot{topFlp, buildTriggerCond(topFlp, nbaTrigVscp, g.m_keep)},
            buildTriggerCond(topFlp, nbaTrigVscp, g.m_dropped)};
        AstIf* const postIfp = new AstIf{
            topFlp, sleepCondp,
            new AstAssign{topFlp, new AstVarRef{topFlp, dirtyp, VAccess::WRITE},
                          new AstConst{topFlp, AstConst::BitTrue{}}}};
        nbaCallStmtp->addNextHere(postIfp);
    }

    V3Stats::addStat("Optimizations, Clock skip sink groups", groups.size());
    V3Stats::addStat("Optimizations, Clock skip sink deferred calls", totalDeferred);
    V3Stats::addStat("Optimizations, Clock skip sink triggers dropped", totalDroppedTrigs);
    V3Global::dumpCheckGlobalTree("clkskipsink", 0, dumpTree() >= 3);
}

namespace {

bool isConstPoolVar(const AstVarScope* vscp) {
    if (!vscp) return false;
    if (vscp->varp()->isConst() || vscp->varp()->isParam()) return true;
    return vscp->scopep() && v3Global.rootp()->constPoolp()
           && vscp->scopep()->modp() == v3Global.rootp()->constPoolp()->modp();
}

bool equivFixedExpr(const AstNodeExpr* ap, const AstNodeExpr* bp) {
    if (!ap || !bp) return ap == bp;
    if (ap->sameTree(bp)) return true;
    const AstSel* const sa = VN_CAST(ap, Sel);
    const AstSel* const sb = VN_CAST(bp, Sel);
    if (sa && sb && BitRange::fixedSelect(sa) && BitRange::fixedSelect(sb)) {
        return sa->lsbConst() == sb->lsbConst() && sa->widthConst() == sb->widthConst()
               && equivFixedExpr(sa->fromp(), sb->fromp());
    }
    return false;
}

bool isEpochStatementAllowed(const AstNode* nodep, bool allowDlyAssign, bool allowAssert) {
    if (nodep->isTimingControl()) return false;
    if (allowAssert) {
        if (VN_IS(nodep, Stop) || VN_IS(nodep, Display) || VN_IS(nodep, SFormatF)
            || VN_IS(nodep, CMethodHard) || VN_IS(nodep, ScopeName) || VN_IS(nodep, Text)
            || VN_IS(nodep, Time)) {
            return true;
        }
        if (const AstCExpr* const cep = VN_CAST(nodep, CExpr)) {
            bool isAssertGuard = false;
            cep->foreach([&](const AstText* tp) {
                if (tp->text().find("assertOn()") != string::npos) isAssertGuard = true;
            });
            if (isAssertGuard) return true;
        }
    }
    if (!nodep->isPure()) return false;
    if (VN_IS(nodep, NodeStmt)) {
        if (VN_IS(nodep, Assign) || VN_IS(nodep, AssignW) || VN_IS(nodep, If)
            || VN_IS(nodep, Comment) || VN_IS(nodep, CReset) || VN_IS(nodep, JumpBlock)
            || VN_IS(nodep, JumpGo) || VN_IS(nodep, JumpLabel)) {
            return true;
        }
        if (allowDlyAssign
            && (VN_IS(nodep, AssignPre) || VN_IS(nodep, AssignDly) || VN_IS(nodep, AssignPost))) {
            return true;
        }
        return false;
    }
    return !(VN_IS(nodep, CExpr) || VN_IS(nodep, CCall) || VN_IS(nodep, CMethodHard)
             || VN_IS(nodep, CMethodCall) || VN_IS(nodep, CNew) || VN_IS(nodep, UCFunc)
             || VN_IS(nodep, FuncRef) || VN_IS(nodep, TaskRef) || VN_IS(nodep, VarXRef)
             || VN_IS(nodep, Display) || VN_IS(nodep, Finish) || VN_IS(nodep, Stop)
             || VN_IS(nodep, MonitorOff) || VN_IS(nodep, FOpen) || VN_IS(nodep, FClose)
             || VN_IS(nodep, ReadMem) || VN_IS(nodep, WriteMem) || VN_IS(nodep, Rand)
             || VN_IS(nodep, CStmt) || VN_IS(nodep, SysFuncAsTask) || VN_IS(nodep, Time)
             || VN_IS(nodep, Assert) || VN_IS(nodep, CoverInc) || VN_IS(nodep, CoverToggle)
             || VN_IS(nodep, FireEvent) || VN_IS(nodep, Sampled));
}

bool isPureEpochTree(const AstNode* rootp, bool allowDlyAssign, bool allowAssert) {
    if (!rootp) return true;
    bool ok = true;
    rootp->foreach([&](const AstNode* nodep) {
        if (!ok) return;
        if (nodep != rootp && !isEpochStatementAllowed(nodep, allowDlyAssign, allowAssert)) {
            ok = false;
            return;
        }
        if (const AstVarRef* const vrp = VN_CAST(nodep, VarRef)) {
            if (!vrp->varScopep() || vrp->varp()->isFuncLocal()) ok = false;
        }
    });
    return ok;
}

bool isPureEpochRange(const std::vector<AstNode*>& stmts, bool allowDlyAssign, bool allowAssert) {
    for (const AstNode* const sp : stmts) {
        if (!isEpochStatementAllowed(sp, allowDlyAssign, allowAssert)
            || !isPureEpochTree(sp, allowDlyAssign, allowAssert)) {
            return false;
        }
    }
    return true;
}

bool isSubScopeOf(const AstScope* childp, const AstScope* ancp) {
    if (!childp || !ancp) return false;
    for (const AstScope* sp = childp; sp; sp = sp->aboveScopep()) {
        if (sp == ancp) return true;
    }
    return false;
}

int scopeDepth(const AstScope* scopep, const AstScope* topScopep) {
    int d = 0;
    for (const AstScope* sp = scopep; sp && sp != topScopep; sp = sp->aboveScopep()) ++d;
    return d;
}

AstConst* epochU64Const(FileLine* flp, uint64_t val) {
    return new AstConst{flp, AstConst::Unsized64{}, val};
}

AstConst* epochZeroConstLike(FileLine* flp, AstNodeDType* dtp) {
    V3Number num{flp, dtp->width(), 0};
    AstConst* const cp = new AstConst{flp, num};
    cp->dtypeFrom(dtp);
    return cp;
}

AstConst* epochOneBitConst(FileLine* flp, bool val) {
    return val ? new AstConst{flp, AstConst::BitTrue{}} : new AstConst{flp, AstConst::BitFalse{}};
}

AstNodeExpr* cloneReadExpr(const AstNodeExpr* exprp) {
    AstNodeExpr* const cp = const_cast<AstNodeExpr*>(exprp)->cloneTree(false);
    cp->foreach([](AstVarRef* refp) { refp->access(VAccess::READ); });
    return cp;
}

AstNodeExpr* toOneBitExpr(FileLine* flp, AstNodeExpr* exprp) {
    if (exprp->width() == 1) return exprp;
    return new AstNeq{flp, exprp, epochZeroConstLike(flp, exprp->dtypep())};
}

AstNodeExpr* bitExprToU64At(FileLine* flp, AstNodeExpr* exprp, uint32_t lane) {
    AstNodeExpr* const b1 = toOneBitExpr(flp, exprp);
    AstNodeExpr* ext = new AstExtend{flp, b1, 64};
    if (lane > 0) ext = new AstShiftL{flp, ext, new AstConst{flp, lane}, 64};
    return ext;
}

AstNodeExpr* testMaskBit(FileLine* flp, AstVarScope* maskVscp, uint32_t lane) {
    return new AstNeq{flp,
                      new AstAnd{flp, new AstVarRef{flp, maskVscp, VAccess::READ},
                                 epochU64Const(flp, uint64_t{1} << lane)},
                      epochU64Const(flp, 0ULL)};
}

uint64_t lowOnesMask(size_t n) {
    return (n >= 64) ? ~uint64_t{0} : ((uint64_t{1} << n) - 1ULL);
}

AstNodeExpr* foldClonedExpr(AstNodeExpr* nodep, const std::vector<const AstNodeExpr*>& trueExprs,
                            const std::vector<const AstNodeExpr*>& falseExprs,
                            const std::unordered_map<AstVarScope*, const AstNodeExpr*>& varSubst) {
    FileLine* const flp = nodep->fileline();
    const auto finishWith = [](AstNodeExpr* oldp, AstNodeExpr* newp) -> AstNodeExpr* {
        if (oldp == newp) return oldp;
        if (oldp->backp()) oldp->replaceWith(newp);
        VL_DO_DANGLING(oldp->deleteTree(), oldp);
        return newp;
    };

    for (const AstNodeExpr* const tp : trueExprs) {
        if (tp && nodep->width() == 1 && equivFixedExpr(nodep, tp)) {
            AstNodeDType* const dtp = nodep->dtypep();
            V3Number num{flp, 1, 1};
            AstConst* const cp = new AstConst{flp, num};
            cp->dtypeFrom(dtp);
            return finishWith(nodep, cp);
        }
    }
    for (const AstNodeExpr* const fp : falseExprs) {
        if (fp && equivFixedExpr(nodep, fp)) {
            AstNodeDType* const dtp = nodep->dtypep();
            return finishWith(nodep, epochZeroConstLike(flp, dtp));
        }
    }
    if (AstVarRef* const vrp = VN_CAST(nodep, VarRef)) {
        if (vrp->access().isReadOnly()) {
            const auto it = varSubst.find(vrp->varScopep());
            if (it != varSubst.end() && it->second) {
                return finishWith(nodep, cloneReadExpr(it->second));
            }
        }
        return nodep;
    }

    const auto foldChild = [&](AstNodeExpr* childp) {
        return foldClonedExpr(childp, trueExprs, falseExprs, varSubst);
    };

    if (AstCond* const condp = VN_CAST(nodep, Cond)) {
        foldChild(condp->condp());
        if (const AstConst* const cc = VN_CAST(condp->condp(), Const)) {
            if (!cc->num().isFourState()) {
                AstNodeExpr* const chosen = cc->isNeqZero() ? condp->thenp() : condp->elsep();
                chosen->unlinkFrBack();
                AstNodeExpr* const foldedChosen = foldChild(chosen);
                return finishWith(condp, foldedChosen);
            }
        }
        foldChild(condp->thenp());
        foldChild(condp->elsep());
        if (condp->thenp()->sameTree(condp->elsep())) {
            AstNodeExpr* const chosen = condp->thenp();
            chosen->unlinkFrBack();
            return finishWith(condp, chosen);
        }
        return condp;
    }
    if (AstAnd* const andp = VN_CAST(nodep, And)) {
        foldChild(andp->lhsp());
        foldChild(andp->rhsp());
        const AstConst* const lc = VN_CAST(andp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(andp->rhsp(), Const);
        if ((lc && !lc->num().isFourState() && lc->num().isEqZero())
            || (rc && !rc->num().isFourState() && rc->num().isEqZero())) {
            AstNodeDType* const dtp = andp->dtypep();
            return finishWith(andp, epochZeroConstLike(flp, dtp));
        }
        if (lc && !lc->num().isFourState() && lc->num().isEqAllOnes(andp->width())) {
            AstNodeExpr* const r = andp->rhsp();
            r->unlinkFrBack();
            return finishWith(andp, r);
        }
        if (rc && !rc->num().isFourState() && rc->num().isEqAllOnes(andp->width())) {
            AstNodeExpr* const l = andp->lhsp();
            l->unlinkFrBack();
            return finishWith(andp, l);
        }
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            AstNodeDType* const dtp = andp->dtypep();
            V3Number out{flp, andp->width(), 0};
            out.opAnd(lc->num(), rc->num());
            AstConst* const cp = new AstConst{flp, out};
            cp->dtypeFrom(dtp);
            return finishWith(andp, cp);
        }
        return andp;
    }
    if (AstOr* const orp = VN_CAST(nodep, Or)) {
        foldChild(orp->lhsp());
        foldChild(orp->rhsp());
        const AstConst* const lc = VN_CAST(orp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(orp->rhsp(), Const);
        if (lc && !lc->num().isFourState() && lc->num().isEqZero()) {
            AstNodeExpr* const r = orp->rhsp();
            r->unlinkFrBack();
            return finishWith(orp, r);
        }
        if (rc && !rc->num().isFourState() && rc->num().isEqZero()) {
            AstNodeExpr* const l = orp->lhsp();
            l->unlinkFrBack();
            return finishWith(orp, l);
        }
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            AstNodeDType* const dtp = orp->dtypep();
            V3Number out{flp, orp->width(), 0};
            out.opOr(lc->num(), rc->num());
            AstConst* const cp = new AstConst{flp, out};
            cp->dtypeFrom(dtp);
            return finishWith(orp, cp);
        }
        return orp;
    }
    if (AstLogAnd* const landp = VN_CAST(nodep, LogAnd)) {
        foldChild(landp->lhsp());
        foldChild(landp->rhsp());
        const AstConst* const lc = VN_CAST(landp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(landp->rhsp(), Const);
        if ((lc && !lc->num().isFourState() && lc->num().isEqZero())
            || (rc && !rc->num().isFourState() && rc->num().isEqZero())) {
            return finishWith(landp, epochOneBitConst(flp, false));
        }
        if (lc && !lc->num().isFourState() && lc->isNeqZero() && rc && !rc->num().isFourState()
            && rc->isNeqZero()) {
            return finishWith(landp, epochOneBitConst(flp, true));
        }
        return landp;
    }
    if (AstLogOr* const lorp = VN_CAST(nodep, LogOr)) {
        foldChild(lorp->lhsp());
        foldChild(lorp->rhsp());
        const AstConst* const lc = VN_CAST(lorp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(lorp->rhsp(), Const);
        if ((lc && !lc->num().isFourState() && lc->isNeqZero())
            || (rc && !rc->num().isFourState() && rc->isNeqZero())) {
            return finishWith(lorp, epochOneBitConst(flp, true));
        }
        if (lc && !lc->num().isFourState() && lc->num().isEqZero() && rc && !rc->num().isFourState()
            && rc->num().isEqZero()) {
            return finishWith(lorp, epochOneBitConst(flp, false));
        }
        return lorp;
    }
    if (AstNot* const notp = VN_CAST(nodep, Not)) {
        foldChild(notp->lhsp());
        if (const AstConst* const lc = VN_CAST(notp->lhsp(), Const)) {
            if (!lc->num().isFourState()) {
                AstNodeDType* const dtp = notp->dtypep();
                V3Number out{flp, notp->width(), 0};
                out.opNot(lc->num());
                AstConst* const cp = new AstConst{flp, out};
                cp->dtypeFrom(dtp);
                return finishWith(notp, cp);
            }
        }
        return notp;
    }
    if (AstLogNot* const lnotp = VN_CAST(nodep, LogNot)) {
        foldChild(lnotp->lhsp());
        if (const AstConst* const lc = VN_CAST(lnotp->lhsp(), Const)) {
            if (!lc->num().isFourState()) {
                const bool z = lc->num().isEqZero();
                return finishWith(lnotp, epochOneBitConst(flp, z));
            }
        }
        return lnotp;
    }
    if (AstExtend* const extp = VN_CAST(nodep, Extend)) {
        foldChild(extp->lhsp());
        if (const AstConst* const lc = VN_CAST(extp->lhsp(), Const)) {
            if (!lc->num().isFourState()) {
                AstNodeDType* const dtp = extp->dtypep();
                V3Number out{flp, extp->width(), 0};
                out.opAssign(lc->num());
                AstConst* const cp = new AstConst{flp, out};
                cp->dtypeFrom(dtp);
                return finishWith(extp, cp);
            }
        }
        return extp;
    }
    if (AstShiftR* const shrp = VN_CAST(nodep, ShiftR)) {
        foldChild(shrp->lhsp());
        foldChild(shrp->rhsp());
        const AstConst* const lc = VN_CAST(shrp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(shrp->rhsp(), Const);
        if (lc && !lc->num().isFourState() && lc->num().isEqZero()) {
            AstNodeDType* const dtp = shrp->dtypep();
            return finishWith(shrp, epochZeroConstLike(flp, dtp));
        }
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            AstNodeDType* const dtp = shrp->dtypep();
            V3Number out{flp, shrp->width(), 0};
            out.opShiftR(lc->num(), rc->num());
            AstConst* const cp = new AstConst{flp, out};
            cp->dtypeFrom(dtp);
            return finishWith(shrp, cp);
        }
        return shrp;
    }
    if (AstShiftL* const shlp = VN_CAST(nodep, ShiftL)) {
        foldChild(shlp->lhsp());
        foldChild(shlp->rhsp());
        const AstConst* const lc = VN_CAST(shlp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(shlp->rhsp(), Const);
        if (lc && !lc->num().isFourState() && lc->num().isEqZero()) {
            AstNodeDType* const dtp = shlp->dtypep();
            return finishWith(shlp, epochZeroConstLike(flp, dtp));
        }
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            AstNodeDType* const dtp = shlp->dtypep();
            V3Number out{flp, shlp->width(), 0};
            out.opShiftL(lc->num(), rc->num());
            AstConst* const cp = new AstConst{flp, out};
            cp->dtypeFrom(dtp);
            return finishWith(shlp, cp);
        }
        return shlp;
    }
    if (AstSel* const selp = VN_CAST(nodep, Sel)) {
        foldChild(selp->fromp());
        foldChild(selp->lsbp());
        foldChild(selp->widthp());
        const AstConst* const fc = VN_CAST(selp->fromp(), Const);
        const AstConst* const lc = VN_CAST(selp->lsbp(), Const);
        const AstConst* const wc = VN_CAST(selp->widthp(), Const);
        if (fc && !fc->num().isFourState() && fc->num().isEqZero()) {
            AstNodeDType* const dtp = selp->dtypep();
            return finishWith(selp, epochZeroConstLike(flp, dtp));
        }
        if (fc && lc && wc && !fc->num().isFourState() && !lc->num().isFourState()
            && !wc->num().isFourState()) {
            const int lsb = selp->lsbConst();
            const int width = selp->widthConst();
            if (lsb >= 0 && width > 0 && lsb + width <= fc->width()) {
                AstNodeDType* const dtp = selp->dtypep();
                V3Number out{flp, width, 0};
                out.opSel(fc->num(), lsb + width - 1, lsb);
                AstConst* const cp = new AstConst{flp, out};
                cp->dtypeFrom(dtp);
                return finishWith(selp, cp);
            }
        }
        return selp;
    }
    if (AstEq* const eqp = VN_CAST(nodep, Eq)) {
        foldChild(eqp->lhsp());
        foldChild(eqp->rhsp());
        const AstConst* const lc = VN_CAST(eqp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(eqp->rhsp(), Const);
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            V3Number out{flp, 1, 0};
            out.opEq(lc->num(), rc->num());
            return finishWith(eqp, epochOneBitConst(flp, out.isNeqZero()));
        }
        return eqp;
    }
    if (AstNeq* const neqp = VN_CAST(nodep, Neq)) {
        foldChild(neqp->lhsp());
        foldChild(neqp->rhsp());
        const AstConst* const lc = VN_CAST(neqp->lhsp(), Const);
        const AstConst* const rc = VN_CAST(neqp->rhsp(), Const);
        if (lc && rc && !lc->num().isFourState() && !rc->num().isFourState()) {
            V3Number out{flp, 1, 0};
            out.opNeq(lc->num(), rc->num());
            return finishWith(neqp, epochOneBitConst(flp, out.isNeqZero()));
        }
        return neqp;
    }
    return nodep;
}

AstNodeExpr* simplifyExprUnder(
    const AstNodeExpr* exprp, const std::vector<const AstNodeExpr*>& trueExprs,
    const std::vector<const AstNodeExpr*>& falseExprs,
    const std::unordered_map<AstVarScope*, const AstNodeExpr*>& varSubst) {
    return foldClonedExpr(cloneReadExpr(exprp), trueExprs, falseExprs, varSubst);
}

struct DisjointBits final {
    std::vector<BitRange> m_segs;

    void add(BitRange r) {
        if (r.m_width <= 0) return;
        std::vector<BitRange> out;
        for (const BitRange& s : m_segs) {
            if (s.m_lsb + s.m_width < r.m_lsb || r.m_lsb + r.m_width < s.m_lsb) {
                out.push_back(s);
            } else {
                r.include(s);
            }
        }
        out.push_back(r);
        std::sort(out.begin(), out.end(),
                  [](const BitRange& a, const BitRange& b) { return a.m_lsb < b.m_lsb; });
        m_segs = std::move(out);
    }
    bool overlaps(const BitRange& r) const {
        for (const BitRange& s : m_segs) {
            if (s.overlaps(r)) return true;
        }
        return false;
    }
    bool coversBit(int b) const {
        for (const BitRange& s : m_segs) {
            if (b >= s.m_lsb && b < s.m_lsb + s.m_width) return true;
        }
        return false;
    }
    bool coversIntersection(const BitRange& r, const DisjointBits& mask) const {
        for (int b = r.m_lsb; b < r.m_lsb + r.m_width; ++b) {
            if (mask.coversBit(b) && !coversBit(b)) return false;
        }
        return true;
    }
};

int epochVarTotalBits(const AstVarScope* vscp) {
    if (!vscp) return 0;
    if (const AstUnpackArrayDType* const uap
        = VN_CAST(vscp->dtypep()->skipRefp(), UnpackArrayDType)) {
        if (!VN_IS(uap->subDTypep()->skipRefp(), UnpackArrayDType)) {
            const int elems = uap->elementsConst();
            const int elemW = uap->subDTypep()->width();
            if (elems > 0 && elems <= 64 && elemW > 0 && elems * elemW <= 4096) {
                return elems * elemW;
            }
        }
    }
    return vscp->width();
}

BitRange epochRefRange(const AstVarRef* refp) {
    const AstVarScope* const vscp = refp->varScopep();
    if (!vscp) return BitRange::of(refp);
    if (const AstUnpackArrayDType* const uap
        = VN_CAST(vscp->dtypep()->skipRefp(), UnpackArrayDType)) {
        const int totalBits = epochVarTotalBits(vscp);
        if (!VN_IS(uap->subDTypep()->skipRefp(), UnpackArrayDType) && totalBits > vscp->width()) {
            const int elems = uap->elementsConst();
            const int elemW = uap->subDTypep()->width();
            const AstNode* parentp = refp;
            while (parentp->backp() && parentp->backp()->nextp() == parentp) {
                parentp = parentp->backp();
            }
            if (const AstArraySel* const aselp = VN_CAST(parentp->backp(), ArraySel)) {
                if (aselp->fromp() == refp) {
                    if (const AstConst* const ic = VN_CAST(aselp->bitp(), Const)) {
                        if (!ic->num().isFourState()) {
                            const int idx = ic->toSInt();
                            if (idx >= 0 && idx < elems) {
                                BitRange res{idx * elemW, elemW};
                                const AstNode* curp = aselp;
                                while (true) {
                                    const AstNode* pp = curp;
                                    while (pp->backp() && pp->backp()->nextp() == pp) {
                                        pp = pp->backp();
                                    }
                                    const AstSel* const selp = VN_CAST(pp->backp(), Sel);
                                    if (!selp || selp->fromp() != curp) return res;
                                    if (!BitRange::fixedSelect(selp)) return BitRange{0, totalBits};
                                    res.m_lsb += selp->lsbConst();
                                    res.m_width = selp->widthConst();
                                    curp = selp;
                                }
                            }
                        }
                    }
                }
            }
            return BitRange{0, totalBits};
        }
    }
    return BitRange::of(refp);
}

bool extractFixedLhsSlice(AstNodeExpr* lhsp, AstVarScope*& vscpOut, BitRange& rangeOut,
                          const std::unordered_map<AstVarScope*, const AstNodeExpr*>* substp
                          = nullptr,
                          bool allowSmallUnpackElem = false) {
    if (AstVarRef* const vrp = VN_CAST(lhsp, VarRef)) {
        vscpOut = vrp->varScopep();
        if (!vscpOut) return false;
        if (VN_IS(vscpOut->dtypep()->skipRefp(), UnpackArrayDType)) return false;
        rangeOut = BitRange{0, vscpOut->width()};
        return true;
    }
    if (allowSmallUnpackElem) {
        if (AstArraySel* const aselp = VN_CAST(lhsp, ArraySel)) {
            AstVarRef* const vrp = VN_CAST(aselp->fromp(), VarRef);
            const AstConst* const ic = VN_CAST(aselp->bitp(), Const);
            if (vrp && vrp->varScopep() && ic && !ic->num().isFourState()) {
                AstVarScope* const v = vrp->varScopep();
                if (const AstUnpackArrayDType* const uap
                    = VN_CAST(v->dtypep()->skipRefp(), UnpackArrayDType)) {
                    const int totalBits = epochVarTotalBits(v);
                    const int elems = uap->elementsConst();
                    const int elemW = uap->subDTypep()->width();
                    const int idx = ic->toSInt();
                    if (!VN_IS(uap->subDTypep()->skipRefp(), UnpackArrayDType)
                        && totalBits == elems * elemW && idx >= 0 && idx < elems) {
                        vscpOut = v;
                        rangeOut = BitRange{idx * elemW, elemW};
                        return true;
                    }
                }
            }
        }
    }
    if (AstSel* const selp = VN_CAST(lhsp, Sel)) {
        const AstConst* const wc = VN_CAST(selp->widthp(), Const);
        if (!wc || wc->num().isFourState()) return false;
        int lsb = -1;
        if (const AstConst* const lc = VN_CAST(selp->lsbp(), Const)) {
            if (!lc->num().isFourState()) lsb = selp->lsbConst();
        } else if (substp) {
            AstNodeExpr* const foldedLsbp = simplifyExprUnder(selp->lsbp(), {}, {}, *substp);
            if (const AstConst* const lc = VN_CAST(foldedLsbp, Const)) {
                if (!lc->num().isFourState()) lsb = lc->toSInt();
            }
            VL_DO_DANGLING(foldedLsbp->deleteTree(), foldedLsbp);
        }
        const int w = selp->widthConst();
        if (lsb < 0 || w <= 0) return false;
        if (AstVarRef* const vrp = VN_CAST(selp->fromp(), VarRef)) {
            if (!vrp->varScopep()) return false;
            if (VN_IS(vrp->varScopep()->dtypep()->skipRefp(), UnpackArrayDType)) return false;
            if (lsb + w > vrp->varScopep()->width()) return false;
            vscpOut = vrp->varScopep();
            rangeOut = BitRange{lsb, w};
            return true;
        }
        if (allowSmallUnpackElem && VN_IS(selp->fromp(), ArraySel)) {
            AstVarScope* baseVscp = nullptr;
            BitRange elemRange{0, 0};
            if (extractFixedLhsSlice(selp->fromp(), baseVscp, elemRange, substp, true)
                && lsb + w <= elemRange.m_width) {
                vscpOut = baseVscp;
                rangeOut = BitRange{elemRange.m_lsb + lsb, w};
                return true;
            }
        }
    }
    return false;
}

std::unordered_map<AstVarScope*, DisjointBits> collectGuaranteedDefs(AstNode* listp) {
    std::unordered_map<AstVarScope*, DisjointBits> defs;
    for (AstNode* np = listp; np; np = np->nextp()) {
        if (AstNodeAssign* const ap = VN_CAST(np, NodeAssign)) {
            AstVarScope* lv = nullptr;
            BitRange lr{0, 0};
            if (extractFixedLhsSlice(ap->lhsp(), lv, lr, nullptr, true)) defs[lv].add(lr);
        } else if (AstIf* const ifp = VN_CAST(np, If)) {
            if (ifp->thensp() && ifp->elsesp()) {
                const auto tDef = collectGuaranteedDefs(ifp->thensp());
                const auto eDef = collectGuaranteedDefs(ifp->elsesp());
                for (const auto& kv : tDef) {
                    const auto eit = eDef.find(kv.first);
                    if (eit == eDef.end()) continue;
                    const int totW = epochVarTotalBits(kv.first);
                    for (int b = 0; b < totW; ++b) {
                        if (kv.second.coversBit(b) && eit->second.coversBit(b)) {
                            defs[kv.first].add(BitRange{b, 1});
                        }
                    }
                }
            }
        }
    }
    return defs;
}

bool exprEqualsSlice(const AstNodeExpr* exprp, AstVarScope* vscp, const BitRange& range) {
    if (range.m_lsb == 0 && range.m_width == vscp->width()) {
        if (const AstVarRef* const vrp = VN_CAST(exprp, VarRef)) {
            return vrp->varScopep() == vscp;
        }
    }
    if (const AstSel* const selp = VN_CAST(exprp, Sel)) {
        const AstVarRef* const vrp = VN_CAST(selp->fromp(), VarRef);
        if (!vrp || vrp->varScopep() != vscp || !BitRange::fixedSelect(selp)) return false;
        return selp->lsbConst() == range.m_lsb && selp->widthConst() == range.m_width;
    }
    return false;
}

struct EpochNbaSite final {
    AstIf* m_ifp = nullptr;
    AstStmtExpr* m_stmtp = nullptr;
    AstCCall* m_callp = nullptr;
    AstCFunc* m_calleep = nullptr;
    std::set<uint32_t> m_triggers;
    size_t m_order = 0;
};

void collectEpochNbaSites(AstNode* stmtsp, std::vector<EpochNbaSite>& sites,
                          std::unordered_set<const AstCFunc*>& dispatchFuncs,
                          std::unordered_set<const AstCFunc*>& leafFuncs,
                          std::unordered_set<AstVarScope*>& pinnedExtWrite,
                          AstVarScope*& nbaTrigVscp) {
    for (AstNode* nodep = stmtsp; nodep; nodep = nodep->nextp()) {
        if (AstStmtExpr* const stmtp = VN_CAST(nodep, StmtExpr)) {
            AstCCall* const callp = VN_CAST(stmtp->exprp(), CCall);
            if (callp && callp->funcp() && callp->funcp()->name().rfind("_eval_nba__", 0) == 0) {
                dispatchFuncs.insert(callp->funcp());
                collectEpochNbaSites(callp->funcp()->stmtsp(), sites, dispatchFuncs, leafFuncs,
                                     pinnedExtWrite, nbaTrigVscp);
                continue;
            }
        }
        if (AstIf* const ifp = VN_CAST(nodep, If)) {
            std::set<uint32_t> trigs;
            if (!ifp->elsesp() && parseTriggerCond(ifp->condp(), nbaTrigVscp, trigs)
                && !trigs.empty()) {
                for (AstNode* sp = ifp->thensp(); sp; sp = sp->nextp()) {
                    AstStmtExpr* const sep = VN_CAST(sp, StmtExpr);
                    AstCCall* const callp = sep ? VN_CAST(sep->exprp(), CCall) : nullptr;
                    if (callp && callp->funcp()) {
                        EpochNbaSite s;
                        s.m_ifp = ifp;
                        s.m_stmtp = sep;
                        s.m_callp = callp;
                        s.m_calleep = callp->funcp();
                        s.m_triggers = trigs;
                        s.m_order = sites.size();
                        leafFuncs.insert(s.m_calleep);
                        sites.push_back(std::move(s));
                    } else {
                        sp->foreach([&](AstNodeVarRef* refp) {
                            if (refp->varScopep() && refp->access().isWriteOrRW()) {
                                pinnedExtWrite.insert(refp->varScopep());
                            }
                        });
                    }
                }
                continue;
            }
        }
        nodep->foreach([&](AstNodeVarRef* refp) {
            if (refp->varScopep() && refp->access().isWriteOrRW()) {
                pinnedExtWrite.insert(refp->varScopep());
            }
        });
    }
}

struct ValHoldWrite final {
    AstVarScope* m_vscp = nullptr;
    BitRange m_range{0, 0};
    V3Number m_constVal;
    explicit ValHoldWrite(AstVarScope* v, BitRange r, const V3Number& num)
        : m_vscp{v}
        , m_range{r}
        , m_constVal{num} {}
};

struct TwoStepSpec final {
    AstScope* m_scopep = nullptr;
    std::vector<size_t> m_stageSites;
    const AstNodeExpr* m_rstCondp = nullptr;  // nullptr => constant 1'b1
    const AstNodeExpr* m_reqExprp = nullptr;
};

struct PipeHoldSpec final {
    AstScope* m_scopep = nullptr;
    std::vector<size_t> m_stageSites;
    const AstNodeExpr* m_rstCondp = nullptr;  // nullptr => constant 1'b1
    const AstNodeExpr* m_holdBreakTp = nullptr;
    std::vector<ValHoldWrite> m_valHolds;
    std::vector<std::vector<AstNode*>> m_stagePrefixes;  // index 0 unused; 1..M-1 hoisted
};

struct ExtKeyedSpec final {
    AstScope* m_scopep = nullptr;
    std::vector<size_t> m_stageSites;
    std::vector<AstVarScope*> m_extInputs;
};

struct ExtSeqSplitInfo final {
    size_t m_siteIdx = 0;
    std::vector<AstVarScope*> m_preWrites;
    std::vector<AstNode*> m_tailStmts;
    std::vector<AstVarScope*> m_tailWrites;
};

struct MutualFpSpec final {
    AstScope* m_scopep = nullptr;
    std::vector<size_t> m_primarySeqSites;
    std::vector<size_t> m_trailingSeqSites;
    std::vector<std::pair<AstVarScope*, AstVarScope*>> m_trailingCommits;  // (dst, src)
    std::vector<ExtSeqSplitInfo> m_extSites;
    std::vector<size_t> m_combSites;
    std::vector<AstVarScope*> m_seqWrites;
    std::vector<AstVarScope*> m_combWrites;
};

}  // namespace

void V3ClkSkip::clkSkipEpochAll(AstNetlist* netlistp) {
    UINFO(4, __FUNCTION__ << ": " << endl);

    if (v3Global.opt.mtasks()) {
        V3Stats::addStat("Optimizations, Clock skip epoch unsupported model (mtasks)", 1);
        return;
    }

    AstCFunc* const evalp = netlistp->evalp();
    AstCFunc* const evalNbap = netlistp->evalNbap();
    if (!evalp || !evalNbap || !netlistp->topScopep()) return;
    AstScope* const scopeTopp = netlistp->topScopep()->scopep();
    if (!scopeTopp) return;
    FileLine* const topFlp = netlistp->fileline();

    AstCFunc* staticInitp = nullptr;
    std::vector<AstCFunc*> allFuncs;
    std::unordered_map<const AstCFunc*, size_t> callCount;
    netlistp->foreach([&](AstCFunc* funcp) {
        allFuncs.push_back(funcp);
        if (funcp->name() == "_eval_static") staticInitp = funcp;
    });
    netlistp->foreach([&](AstCCall* callp) {
        if (callp->funcp()) ++callCount[callp->funcp()];
    });
    if (!staticInitp) return;

    std::vector<EpochNbaSite> sites;
    std::unordered_set<const AstCFunc*> nbaDispatchFuncs{evalNbap};
    std::unordered_set<const AstCFunc*> rawLeafFuncs;
    std::unordered_set<AstVarScope*> pinnedExtWrite;
    AstVarScope* nbaTrigVscp = nullptr;
    collectEpochNbaSites(evalNbap->stmtsp(), sites, nbaDispatchFuncs, rawLeafFuncs, pinnedExtWrite,
                         nbaTrigVscp);
    if (sites.empty()) return;

    const auto isColdFunc = [](const AstCFunc* fp) {
        const string& n = fp->name();
        return n == "_eval_static" || n == "_eval_initial" || n == "_eval_settle"
               || n == "_eval_stl" || n == "_eval_triggers__stl" || n == "_ctor_var_reset"
               || n.rfind("_stl_", 0) == 0 || n.rfind("_eval_initial__", 0) == 0
               || n.rfind("_eval_static__", 0) == 0 || n.rfind("_ctor_var_reset", 0) == 0;
    };

    std::unordered_set<const AstCFunc*> candidateLeafFuncs;
    for (const EpochNbaSite& s : sites) {
        AstCFunc* const fp = s.m_calleep;
        if (!fp || fp->isCoroutine() || fp->argsp() || !fp->argTypes().empty()) continue;
        if (!fp->scopep() || fp->scopep() == scopeTopp) continue;
        if (callCount[fp] != 1) continue;
        candidateLeafFuncs.insert(fp);
    }

    // Track writers, cold invalidators, and function-local confinement across the netlist.
    std::unordered_map<AstVarScope*, DisjointBits> hotWriteBits;
    std::unordered_map<AstVarScope*, std::unordered_set<AstCFunc*>> hotWriterFuncs;
    std::unordered_map<AstVarScope*, std::vector<AstCFunc*>> coldWriterFuncs;
    std::unordered_map<AstVarScope*, std::unordered_set<const AstCFunc*>> allReferencingFuncs;
    std::unordered_set<const AstVarRef*> coveredLhsRefs;

    for (AstCFunc* const fp : allFuncs) {
        const bool isCand = candidateLeafFuncs.count(fp) > 0;
        const bool isCold = isColdFunc(fp);
        fp->foreach([&](AstNodeAssign* assignp) {
            assignp->lhsp()->foreach([&](AstVarRef* refp) {
                AstVarScope* const vscp = refp->varScopep();
                if (!vscp || vscp->varp()->isFuncLocal() || !refp->access().isWriteOrRW()) return;
                coveredLhsRefs.insert(refp);
                if (isCand) {
                    hotWriteBits[vscp].add(epochRefRange(refp));
                    hotWriterFuncs[vscp].insert(fp);
                } else if (isCold) {
                    auto& cw = coldWriterFuncs[vscp];
                    if (std::find(cw.begin(), cw.end(), fp) == cw.end()) cw.push_back(fp);
                } else {
                    pinnedExtWrite.insert(vscp);
                }
            });
        });
        fp->foreach([&](AstVarRef* refp) {
            AstVarScope* const vscp = refp->varScopep();
            if (!vscp || vscp->varp()->isFuncLocal()) return;
            if (!isCold) allReferencingFuncs[vscp].insert(fp);
            if (refp->access().isWriteOrRW() && !coveredLhsRefs.count(refp)) {
                pinnedExtWrite.insert(vscp);
            }
        });
    }

    const auto pinOpaque = [&](AstNode* nodep) {
        nodep->foreach([&](AstNodeVarRef* refp) {
            if (refp->varScopep()) pinnedExtWrite.insert(refp->varScopep());
        });
    };
    netlistp->foreach([&](AstCStmt* nodep) { pinOpaque(nodep); });
    netlistp->foreach([&](AstCExpr* nodep) { pinOpaque(nodep); });
    netlistp->foreach([&](AstUCFunc* nodep) { pinOpaque(nodep); });
    std::unordered_set<AstVarScope*> publicUnpackMemVars;
    netlistp->foreach([&](AstVarScope* vscp) {
        const AstVar* const varp = vscp->varp();
        if (varp->isPrimaryIO() || varp->isForceable() || varp->isWrittenByDpi()
            || varp->isWrittenBySuspendable() || varp->isUsedVirtIface() || varp->isClassMember()
            || varp->isSc() || varp->isFuncLocal() || varp->direction() == VDirection::INOUT
            || varp->isLatched()) {
            pinnedExtWrite.insert(vscp);
        } else if (varp->isSigPublic()) {
            if (VN_IS(vscp->dtypep()->skipRefp(), UnpackArrayDType)) {
                publicUnpackMemVars.insert(vscp);
            } else {
                pinnedExtWrite.insert(vscp);
            }
        }
    });

    // Helper: identify staging temps confined strictly to a single AstCFunc (e.g. __Vdlyvset/val/lsb/dim).
    const auto computeStagingTemps = [&](const AstCFunc* fp, const AstScope* scopep) {
        std::unordered_set<AstVarScope*> staging;
        std::unordered_set<AstVarScope*> writtenFirst;
        std::unordered_set<AstVarScope*> readBeforeWrite;
        for (AstNode* sp = fp->stmtsp(); sp; sp = sp->nextp()) {
            if (const AstNodeAssign* const ap = VN_CAST(sp, NodeAssign)) {
                ap->rhsp()->foreach([&](const AstVarRef* r) {
                    AstVarScope* const v = r->varScopep();
                    if (v && !writtenFirst.count(v)) readBeforeWrite.insert(v);
                });
                if (const AstVarRef* const lvr = VN_CAST(ap->lhsp(), VarRef)) {
                    AstVarScope* const v = lvr->varScopep();
                    if (v && !readBeforeWrite.count(v)) writtenFirst.insert(v);
                } else {
                    ap->lhsp()->foreach([&](const AstVarRef* r) {
                        AstVarScope* const v = r->varScopep();
                        if (v && r->access().isReadOrRW() && !writtenFirst.count(v)) {
                            readBeforeWrite.insert(v);
                        }
                    });
                }
            } else {
                sp->foreach([&](const AstVarRef* r) {
                    AstVarScope* const v = r->varScopep();
                    if (!v || v->scopep() != scopep || !r->access().isWriteOrRW()) return;
                    if (v->varp()->name().rfind("__Vdlyv", 0) == 0) {
                        writtenFirst.insert(v);
                    }
                });
            }
        }
        for (AstVarScope* const v : writtenFirst) {
            if (v->scopep() != scopep || pinnedExtWrite.count(v)) continue;
            const auto it = allReferencingFuncs.find(v);
            if (it != allReferencingFuncs.end() && it->second.size() == 1
                && it->second.count(fp)) {
                if (v->varp()->name().rfind("__Vdly", 0) == 0) {
                    staging.insert(v);
                }
            }
        }
        return staging;
    };

    // Collect candidate scopes sorted top-down by depth then name.
    std::set<AstScope*> uniqueScopes;
    for (const EpochNbaSite& s : sites) {
        if (!candidateLeafFuncs.count(s.m_calleep)) continue;
        for (AstScope* sp = s.m_calleep->scopep(); sp && sp != scopeTopp; sp = sp->aboveScopep()) {
            uniqueScopes.insert(sp);
        }
    }
    std::vector<AstScope*> sortedScopes(uniqueScopes.begin(), uniqueScopes.end());
    std::sort(sortedScopes.begin(), sortedScopes.end(), [&](AstScope* a, AstScope* b) {
        const int da = scopeDepth(a, scopeTopp);
        const int db = scopeDepth(b, scopeTopp);
        if (da != db) return da < db;
        return a->name() < b->name();
    });

    std::unordered_set<AstScope*> claimedScopes;
    std::unordered_map<size_t, TwoStepSpec> twoStepBySite;
    std::unordered_map<AstScope*, PipeHoldSpec> pipeHoldByScope;
    std::unordered_map<AstScope*, ExtKeyedSpec> extKeyedByScope;
    std::unordered_map<AstScope*, MutualFpSpec> mutualFpByScope;

    const auto collectSubtreeVars = [&](AstScope* rootScopep) {
        std::unordered_set<AstVarScope*> vars;
        for (const auto& kv : allReferencingFuncs) {
            if (isSubScopeOf(kv.first->scopep(), rootScopep)) vars.insert(kv.first);
        }
        for (const auto& kv : coldWriterFuncs) {
            if (isSubScopeOf(kv.first->scopep(), rootScopep)) vars.insert(kv.first);
        }
        return vars;
    };

    for (AstScope* const S : sortedScopes) {
        if (claimedScopes.count(S)) continue;
        // Skip if any descendant scope was already claimed.
        bool descClaimed = false;
        std::vector<size_t> subSites;
        for (size_t idx = 0; idx < sites.size(); ++idx) {
            AstCFunc* const fp = sites[idx].m_calleep;
            if (!fp || !isSubScopeOf(fp->scopep(), S)) continue;
            if (!candidateLeafFuncs.count(fp) || claimedScopes.count(fp->scopep())) {
                descClaimed = true;
                break;
            }
            subSites.push_back(idx);
        }
        if (descClaimed || subSites.empty()) continue;

        // Check ownership closure across S's entire subtree.
        bool ownershipClosed = true;
        string rejectWhy;
        bool hasPublicMemWrite = false;
        for (const size_t sidx : subSites) {
            sites[sidx].m_calleep->foreach([&](AstVarRef* refp) {
                if (!ownershipClosed || !refp->access().isWriteOrRW()) return;
                AstVarScope* const w = refp->varScopep();
                if (!w || w->varp()->isFuncLocal()) return;
                if (publicUnpackMemVars.count(w)) hasPublicMemWrite = true;
                if (!isSubScopeOf(w->scopep(), S)) {
                    ownershipClosed = false;
                    rejectWhy = "writes external var " + w->varp()->name();
                    return;
                }
                if (pinnedExtWrite.count(w)) {
                    ownershipClosed = false;
                    rejectWhy = "writes pinned var " + w->varp()->name();
                    return;
                }
                const auto wit = hotWriterFuncs.find(w);
                if (wit != hotWriterFuncs.end()) {
                    for (AstCFunc* const wfp : wit->second) {
                        if (!isSubScopeOf(wfp->scopep(), S)) {
                            ownershipClosed = false;
                            rejectWhy = "shared hot writer " + wfp->name();
                            break;
                        }
                    }
                }
            });
            if (!ownershipClosed) break;
        }
        if (!ownershipClosed) {
            UINFO(4, "ClkSkipEpoch skip " << S->name() << " (sites=" << subSites.size()
                                          << "): " << rejectWhy << endl);
            continue;
        }
        UINFO(4, "ClkSkipEpoch inspect " << S->name() << " sites=" << subSites.size() << endl);

        const auto claimSubtree = [&]() {
            claimedScopes.insert(S);
            for (const size_t sidx : subSites) claimedScopes.insert(sites[sidx].m_calleep->scopep());
        };

        const bool singleTrigChain = [&]() {
            if (sites[subSites[0]].m_triggers.size() != 1) return false;
            for (size_t i = 1; i < subSites.size(); ++i) {
                if (sites[subSites[i]].m_triggers != sites[subSites[0]].m_triggers) return false;
            }
            return true;
        }();

        // ------------------------------------------------------------------
        // Try Family B1: PipeHoldCascade
        // ------------------------------------------------------------------
        bool matched = false;
        if (!hasPublicMemWrite && singleTrigChain && sites[subSites[0]].m_calleep->scopep() == S
            && sites[subSites[0]].m_calleep->name().find("_nba_sequent__") != string::npos
            && isPureEpochTree(sites[subSites[0]].m_calleep, true, false)) {
            AstCFunc* const f0 = sites[subSites[0]].m_calleep;
            const auto staging0 = computeStagingTemps(f0, S);
            std::vector<AstNode*> allF0;
            for (AstNode* sp = f0->stmtsp(); sp; sp = sp->nextp()) allF0.push_back(sp);
            int lastSeqIdx = -1;
            for (int i = 0; i < static_cast<int>(allF0.size()); ++i) {
                bool isSeq = VN_IS(allF0[i], AssignPre) || VN_IS(allF0[i], AssignDly)
                             || VN_IS(allF0[i], AssignPost);
                if (!isSeq) {
                    allF0[i]->foreach([&](const AstVarRef* r) {
                        if (staging0.count(r->varScopep())) isSeq = true;
                    });
                }
                if (isSeq) lastSeqIdx = i;
            }
            if (lastSeqIdx >= 0
                && (lastSeqIdx + 1 < static_cast<int>(allF0.size()) || subSites.size() >= 2)) {
                std::vector<AstNode*> seqStmts(allF0.begin(), allF0.begin() + lastSeqIdx + 1);
                std::vector<AstNode*> tail0Stmts(allF0.begin() + lastSeqIdx + 1, allF0.end());

                // Collect candidate (rstCond, holdBreakT) pairs from nested AstConds in seqStmts.
                struct CandPair final {
                    const AstNodeExpr* rstp;
                    const AstNodeExpr* tp;
                };
                std::vector<CandPair> cands;
                const auto isExtBitExpr = [&](const AstNodeExpr* ep) {
                    if (!ep || ep->width() != 1) return false;
                    bool ok = true, anyVar = false;
                    ep->foreach([&](const AstVarRef* r) {
                        anyVar = true;
                        if (!r->varScopep() || isSubScopeOf(r->varScopep()->scopep(), S)) {
                            ok = false;
                        }
                    });
                    return ok && anyVar;
                };
                const auto isIntBitExpr = [&](const AstNodeExpr* ep) {
                    if (!ep || ep->width() != 1) return false;
                    bool ok = true, anyVar = false;
                    ep->foreach([&](const AstVarRef* r) {
                        anyVar = true;
                        if (!r->varScopep() || r->varScopep()->scopep() != S
                            || staging0.count(r->varScopep())) {
                            ok = false;
                        }
                    });
                    return ok && anyVar;
                };
                const auto addCand = [&](const AstNodeExpr* rstp, const AstNodeExpr* tp) {
                    for (const auto& c : cands) {
                        const bool sameR = (!c.rstp && !rstp)
                                           || (c.rstp && rstp && equivFixedExpr(c.rstp, rstp));
                        if (sameR && equivFixedExpr(c.tp, tp)) return;
                    }
                    cands.push_back({rstp, tp});
                };
                for (AstNode* const sp : seqStmts) {
                    sp->foreach([&](const AstCond* cp) {
                        if (const AstCond* const inner = VN_CAST(cp->thenp(), Cond)) {
                            if (isExtBitExpr(cp->condp()) && isIntBitExpr(inner->condp())) {
                                addCand(cp->condp(), inner->condp());
                            }
                        } else if (isIntBitExpr(cp->condp())) {
                            addCand(nullptr, cp->condp());
                        }
                    });
                    if (const AstIf* const outerIf = VN_CAST(sp, If)) {
                        if (isExtBitExpr(outerIf->condp()) && outerIf->thensp()) {
                            for (AstNode* tp = outerIf->thensp(); tp; tp = tp->nextp()) {
                                tp->foreach([&](const AstIf* innerIf) {
                                    if (isIntBitExpr(innerIf->condp())) {
                                        addCand(outerIf->condp(), innerIf->condp());
                                    }
                                });
                            }
                        } else if (isIntBitExpr(outerIf->condp())) {
                            addCand(nullptr, outerIf->condp());
                        }
                    }
                }

                // Pre-collect single-constant staging0 assignments (e.g. __Vdlyvlsb__* = 0)
                // so untaken delayed-commit branches still resolve fixed slice LSBs.
                std::unordered_map<AstVarScope*, const AstNodeExpr*> staticStagingConst;
                std::unordered_set<AstVarScope*> multiStagingAssign;
                for (AstNode* const sp : seqStmts) {
                    sp->foreach([&](const AstNodeAssign* ap) {
                        const AstVarRef* const lvr = VN_CAST(ap->lhsp(), VarRef);
                        if (!lvr || !staging0.count(lvr->varScopep())) return;
                        AstVarScope* const sv = lvr->varScopep();
                        if (multiStagingAssign.count(sv)) return;
                        if (const AstConst* const rc = VN_CAST(ap->rhsp(), Const)) {
                            if (!rc->num().isFourState()) {
                                const auto it = staticStagingConst.find(sv);
                                if (it == staticStagingConst.end()) {
                                    staticStagingConst[sv] = rc;
                                } else if (!it->second->sameTree(rc)) {
                                    staticStagingConst.erase(it);
                                    multiStagingAssign.insert(sv);
                                }
                                return;
                            }
                        }
                        staticStagingConst.erase(sv);
                        multiStagingAssign.insert(sv);
                    });
                }

                for (const CandPair& cand : cands) {
                    std::vector<const AstNodeExpr*> trues;
                    if (cand.rstp) trues.push_back(cand.rstp);
                    std::vector<const AstNodeExpr*> falses{cand.tp};
                    std::unordered_map<AstVarScope*, const AstNodeExpr*> subst = staticStagingConst;
                    std::vector<AstNodeExpr*> ownedFolded;
                    std::unordered_map<AstVarScope*, DisjointBits> heldRanges;
                    std::unordered_map<AstVarScope*, DisjointBits> untakenHeldCandidates;
                    std::unordered_map<AstVarScope*, DisjointBits> valRanges;
                    std::vector<ValHoldWrite> valHolds;
                    bool seqOk = true;

                    const auto noteUntakenBranch = [&](AstNode* untakenListp) {
                        for (AstNode* unp = untakenListp; unp; unp = unp->nextp()) {
                            unp->foreach([&](AstNodeAssign* uap) {
                                AstVarScope* uv = nullptr;
                                BitRange ur{0, 0};
                                if (extractFixedLhsSlice(uap->lhsp(), uv, ur, &subst)
                                    && uv->scopep() == S && !staging0.count(uv)) {
                                    untakenHeldCandidates[uv].add(ur);
                                }
                            });
                        }
                    };

                    std::function<void(AstNode*)> walkSeq = [&](AstNode* listp) {
                        for (AstNode* np = listp; np && seqOk; np = np->nextp()) {
                            if (VN_IS(np, Comment) || VN_IS(np, CReset)) continue;
                            if (AstIf* const ifp = VN_CAST(np, If)) {
                                AstNodeExpr* const cf
                                    = simplifyExprUnder(ifp->condp(), trues, falses, subst);
                                ownedFolded.push_back(cf);
                                const AstConst* const cc = VN_CAST(cf, Const);
                                if (!cc || cc->num().isFourState()) {
                                    seqOk = false;
                                    return;
                                }
                                noteUntakenBranch(cc->isNeqZero() ? ifp->elsesp() : ifp->thensp());
                                walkSeq(cc->isNeqZero() ? ifp->thensp() : ifp->elsesp());
                                continue;
                            }
                            AstNodeAssign* const ap = VN_CAST(np, NodeAssign);
                            if (!ap) {
                                seqOk = false;
                                return;
                            }
                            AstNodeExpr* const rf
                                = simplifyExprUnder(ap->rhsp(), trues, falses, subst);
                            ownedFolded.push_back(rf);
                            if (AstVarRef* const lvr = VN_CAST(ap->lhsp(), VarRef)) {
                                if (staging0.count(lvr->varScopep())) {
                                    subst[lvr->varScopep()] = rf;
                                    continue;
                                }
                            }
                            AstVarScope* lhsVscp = nullptr;
                            BitRange lhsRange{0, 0};
                            if (!extractFixedLhsSlice(ap->lhsp(), lhsVscp, lhsRange, &subst)
                                || lhsVscp->scopep() != S || staging0.count(lhsVscp)) {
                                seqOk = false;
                                return;
                            }
                            if (exprEqualsSlice(rf, lhsVscp, lhsRange)) {
                                if (valRanges[lhsVscp].overlaps(lhsRange)) seqOk = false;
                                heldRanges[lhsVscp].add(lhsRange);
                            } else if (const AstConst* const rc = VN_CAST(rf, Const)) {
                                if (rc->num().isFourState()
                                    || heldRanges[lhsVscp].overlaps(lhsRange)
                                    || valRanges[lhsVscp].overlaps(lhsRange)) {
                                    seqOk = false;
                                } else {
                                    valRanges[lhsVscp].add(lhsRange);
                                    valHolds.emplace_back(lhsVscp, lhsRange, rc->num());
                                }
                            } else {
                                seqOk = false;
                            }
                        }
                    };
                    for (AstNode* const sp : seqStmts) {
                        if (!seqOk) break;
                        if (VN_IS(sp, Comment) || VN_IS(sp, CReset)) continue;
                        if (AstIf* const ifp = VN_CAST(sp, If)) {
                            AstNodeExpr* const cf
                                = simplifyExprUnder(ifp->condp(), trues, falses, subst);
                            ownedFolded.push_back(cf);
                            const AstConst* const cc = VN_CAST(cf, Const);
                            if (!cc || cc->num().isFourState()) {
                                seqOk = false;
                                break;
                            }
                            noteUntakenBranch(cc->isNeqZero() ? ifp->elsesp() : ifp->thensp());
                            walkSeq(cc->isNeqZero() ? ifp->thensp() : ifp->elsesp());
                            continue;
                        }
                        AstNodeAssign* const ap = VN_CAST(sp, NodeAssign);
                        if (!ap) {
                            seqOk = false;
                            break;
                        }
                        AstNodeExpr* const rf
                            = simplifyExprUnder(ap->rhsp(), trues, falses, subst);
                        ownedFolded.push_back(rf);
                        if (AstVarRef* const lvr = VN_CAST(ap->lhsp(), VarRef)) {
                            if (staging0.count(lvr->varScopep())) {
                                subst[lvr->varScopep()] = rf;
                                continue;
                            }
                        }
                        AstVarScope* lhsVscp = nullptr;
                        BitRange lhsRange{0, 0};
                        if (!extractFixedLhsSlice(ap->lhsp(), lhsVscp, lhsRange, &subst)
                            || lhsVscp->scopep() != S || staging0.count(lhsVscp)) {
                            seqOk = false;
                            break;
                        }
                        if (exprEqualsSlice(rf, lhsVscp, lhsRange)) {
                            if (valRanges[lhsVscp].overlaps(lhsRange)) seqOk = false;
                            heldRanges[lhsVscp].add(lhsRange);
                        } else if (const AstConst* const rc = VN_CAST(rf, Const)) {
                            if (rc->num().isFourState() || heldRanges[lhsVscp].overlaps(lhsRange)
                                || valRanges[lhsVscp].overlaps(lhsRange)) {
                                seqOk = false;
                            } else {
                                valRanges[lhsVscp].add(lhsRange);
                                valHolds.emplace_back(lhsVscp, lhsRange, rc->num());
                            }
                        } else {
                            seqOk = false;
                        }
                    }
                    // Merge untaken-branch register slices (not overwritten by valRanges) into heldRanges!
                    for (const auto& kv : untakenHeldCandidates) {
                        for (const BitRange& r : kv.second.m_segs) {
                            if (!valRanges[kv.first].overlaps(r)) heldRanges[kv.first].add(r);
                        }
                    }

                    if (!seqOk || heldRanges.empty() || valHolds.size() > 4) {
                        for (AstNodeExpr* const ep : ownedFolded) ep->deleteTree();
                        continue;
                    }

                    // Split stages 1..M-1 into feedthrough/assertion prefixes + pure tails.
                    std::unordered_map<AstVarScope*, DisjointBits> feedRanges;
                    std::vector<std::vector<AstNode*>> stagePrefixes(subSites.size());
                    std::vector<std::vector<AstNode*>> stageTails(subSites.size());
                    stageTails[0] = tail0Stmts;
                    bool stagesOk = true;

                    for (size_t st = 1; st < subSites.size() && stagesOk; ++st) {
                        AstCFunc* const fj = sites[subSites[st]].m_calleep;
                        if (fj->name().find("_nba_sequent__") == string::npos) {
                            stagesOk = false;
                            break;
                        }
                        std::vector<AstNode*> stmtsJ;
                        for (AstNode* sp = fj->stmtsp(); sp; sp = sp->nextp()) stmtsJ.push_back(sp);
                        size_t pEnd = 0;
                        if (fj->scopep() == S) {
                            while (pEnd < stmtsJ.size()) {
                                AstNode* const sp = stmtsJ[pEnd];
                                if (VN_IS(sp, Comment)) {
                                    ++pEnd;
                                    continue;
                                }
                                // Feedthrough slice write disjoint from heldRanges & valRanges?
                                AstNodeAssign* const ap
                                    = (VN_IS(sp, Assign) || VN_IS(sp, AssignW))
                                          ? VN_AS(sp, NodeAssign)
                                          : nullptr;
                                if (ap) {
                                    AstVarScope* lv = nullptr;
                                    BitRange lr{0, 0};
                                    bool isFeed = false;
                                    if (extractFixedLhsSlice(ap->lhsp(), lv, lr)
                                        && lv->scopep() == S) {
                                        if (lr.m_width < lv->width()
                                            && !heldRanges[lv].overlaps(lr)
                                            && !valRanges[lv].overlaps(lr)) {
                                            isFeed = true;
                                            feedRanges[lv].add(lr);
                                        } else if (lr.m_width == lv->width()) {
                                            // Check whole-var concat `{ext, SEL(lv, 0, k)}` where
                                            // [0..k-1] is preserved and [k..W-1] is feedthrough.
                                            if (const AstConcat* const catp
                                                = VN_CAST(ap->rhsp(), Concat)) {
                                                const int lowW = catp->rhsp()->width();
                                                const BitRange lowR{0, lowW};
                                                const BitRange hiR{lowW, lv->width() - lowW};
                                                if (exprEqualsSlice(catp->rhsp(), lv, lowR)
                                                    && !heldRanges[lv].overlaps(hiR)
                                                    && !valRanges[lv].overlaps(hiR)) {
                                                    bool extRead = false;
                                                    catp->lhsp()->foreach(
                                                        [&](const AstVarRef* r) {
                                                            if (r->varScopep()
                                                                && !isConstPoolVar(r->varScopep())
                                                                && !isSubScopeOf(
                                                                    r->varScopep()->scopep(), S)) {
                                                                extRead = true;
                                                            }
                                                        });
                                                    if (extRead) {
                                                        isFeed = true;
                                                        feedRanges[lv].add(hiR);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (isFeed && isPureEpochTree(ap, false, false)) {
                                        ++pEnd;
                                        continue;
                                    }
                                }
                                // Assertion AstIf with AstStop and zero writes?
                                if (AstIf* const ifp = VN_CAST(sp, If)) {
                                    bool hasStop = false, hasWrite = false;
                                    ifp->foreach([&](const AstNode* n) {
                                        if (VN_IS(n, Stop)) hasStop = true;
                                        if (const AstVarRef* const r = VN_CAST(n, VarRef)) {
                                            if (r->access().isWriteOrRW()) hasWrite = true;
                                        }
                                    });
                                    if (hasStop && !hasWrite
                                        && isPureEpochTree(ifp, false, true)) {
                                        ++pEnd;
                                        continue;
                                    }
                                }
                                break;
                            }
                        }
                        stagePrefixes[st].assign(stmtsJ.begin(), stmtsJ.begin() + pEnd);
                        stageTails[st].assign(stmtsJ.begin() + pEnd, stmtsJ.end());
                    }

                    // Verify holdBreakT reads no tail-written vars and is disjoint from heldRanges.
                    std::unordered_map<AstVarScope*, DisjointBits> availRanges = heldRanges;
                    std::unordered_map<AstVarScope*, DisjointBits> allTailWrites;

                    for (size_t st = 0; st < subSites.size() && stagesOk; ++st) {
                        AstCFunc* const curStageFuncp = sites[subSites[st]].m_calleep;
                        const auto isLocalBlockTemp = [&](AstVarScope* v) {
                            if (!v || v->varp()->varType() != VVarType::BLOCKTEMP) return false;
                            const auto it = allReferencingFuncs.find(v);
                            return it != allReferencingFuncs.end() && it->second.size() == 1
                                   && it->second.count(curStageFuncp) > 0;
                        };
                        if (!isPureEpochRange(stageTails[st], false, true)) {
                            stagesOk = false;
                            break;
                        }
                        // Check assertion reads in stagePrefixes[st] against availRanges/feed/val.
                        for (AstNode* const psp : stagePrefixes[st]) {
                            if (!VN_IS(psp, If)) continue;
                            psp->foreach([&](const AstVarRef* r) {
                                if (!stagesOk || !r->access().isReadOrRW()) return;
                                AstVarScope* const rv = r->varScopep();
                                if (isConstPoolVar(rv) || isLocalBlockTemp(rv)
                                    || !isSubScopeOf(rv->scopep(), S)) {
                                    return;
                                }
                                const BitRange rr = epochRefRange(r);
                                if (feedRanges[rv].overlaps(rr) || valRanges[rv].overlaps(rr)) {
                                    return;
                                }
                                if (!availRanges[rv].coversIntersection(rr, hotWriteBits[rv])) {
                                    stagesOk = false;
                                }
                            });
                        }
                        // Walk tail statements in order, checking reads before recording writes.
                        std::function<void(AstNode*, bool)> checkTailStmt
                            = [&](AstNode* sp, bool unconditional) {
                                  if (!stagesOk || VN_IS(sp, Comment) || VN_IS(sp, CReset)
                                      || VN_IS(sp, Stop) || VN_IS(sp, JumpGo)
                                      || VN_IS(sp, JumpLabel)) {
                                      return;
                                  }
                                  const auto checkTailRead = [&](const AstVarRef* r) {
                                      if (!stagesOk) return;
                                      AstVarScope* const rv = r->varScopep();
                                      if (isConstPoolVar(rv) || isLocalBlockTemp(rv)) return;
                                      const BitRange rr = epochRefRange(r);
                                      if (!isSubScopeOf(rv->scopep(), S)
                                          || valRanges[rv].overlaps(rr)
                                          || feedRanges[rv].overlaps(rr)
                                          || !availRanges[rv].coversIntersection(
                                              rr, hotWriteBits[rv])) {
                                          stagesOk = false;
                                      }
                                  };
                                  if (AstDisplay* const dp = VN_CAST(sp, Display)) {
                                      dp->foreach(checkTailRead);
                                      return;
                                  }
                                  if (AstJumpBlock* const jbp = VN_CAST(sp, JumpBlock)) {
                                      for (AstNode* jp = jbp->stmtsp(); jp; jp = jp->nextp()) {
                                          checkTailStmt(jp, false);
                                      }
                                      return;
                                  }
                                  if (AstIf* const ifp = VN_CAST(sp, If)) {
                                      ifp->condp()->foreach(checkTailRead);
                                      for (AstNode* tp = ifp->thensp(); tp; tp = tp->nextp()) {
                                          checkTailStmt(tp, false);
                                      }
                                      for (AstNode* ep = ifp->elsesp(); ep; ep = ep->nextp()) {
                                          checkTailStmt(ep, false);
                                      }
                                      if (unconditional && ifp->thensp() && ifp->elsesp()) {
                                          for (const auto& kv : collectGuaranteedDefs(ifp)) {
                                              for (const BitRange& seg : kv.second.m_segs) {
                                                  availRanges[kv.first].add(seg);
                                              }
                                          }
                                      }
                                      return;
                                  }
                                  AstNodeAssign* const ap = VN_CAST(sp, NodeAssign);
                                  if (!ap) {
                                      stagesOk = false;
                                      return;
                                  }
                                  ap->rhsp()->foreach(checkTailRead);
                                  ap->lhsp()->foreach([&](const AstVarRef* r) {
                                      if (!stagesOk) return;
                                      AstVarScope* const v = r->varScopep();
                                      if (!isSubScopeOf(v->scopep(), S)) {
                                          stagesOk = false;
                                          return;
                                      }
                                      const BitRange wr = epochRefRange(r);
                                      if (r->access().isWriteOrRW()) {
                                          if (heldRanges[v].overlaps(wr)
                                              || valRanges[v].overlaps(wr)
                                              || feedRanges[v].overlaps(wr)) {
                                              stagesOk = false;
                                              return;
                                          }
                                          allTailWrites[v].add(wr);
                                      }
                                      if (r->access().isReadOnly()) checkTailRead(r);
                                  });
                                  if (unconditional) {
                                      AstVarScope* lv = nullptr;
                                      BitRange lr{0, 0};
                                      if (extractFixedLhsSlice(ap->lhsp(), lv, lr, nullptr, true)) {
                                          availRanges[lv].add(lr);
                                      }
                                  }
                              };
                        for (AstNode* const tsp : stageTails[st]) checkTailStmt(tsp, true);
                    }

                    if (stagesOk) {
                        cand.tp->foreach([&](const AstVarRef* r) {
                            AstVarScope* const rv = r->varScopep();
                            if (allTailWrites[rv].overlaps(epochRefRange(r))) stagesOk = false;
                        });
                    }

                    for (AstNodeExpr* const ep : ownedFolded) ep->deleteTree();
                    if (stagesOk) {
                        UINFO(4, "ClkSkipEpoch MATCH PipeHold " << S->name()
                                                                << " stages=" << subSites.size()
                                                                << endl);
                        PipeHoldSpec spec;
                        spec.m_scopep = S;
                        spec.m_stageSites = subSites;
                        spec.m_rstCondp = cand.rstp;
                        spec.m_holdBreakTp = cand.tp;
                        spec.m_valHolds = std::move(valHolds);
                        spec.m_stagePrefixes = std::move(stagePrefixes);
                        pipeHoldByScope.emplace(S, std::move(spec));
                        claimSubtree();
                        matched = true;
                        break;
                    } else {
                        UINFO(4, "  B1 stagesFail " << S->name() << endl);
                    }
                }
                if (cands.empty()) UINFO(4, "  B1 noCands " << S->name() << endl);
            } else {
                UINFO(4, "  B1 lastSeqIdx=" << lastSeqIdx << " allF0=" << allF0.size() << " "
                                            << S->name() << endl);
            }
        }
        if (matched) continue;

        // ------------------------------------------------------------------
        // Try Family B2: ExtKeyedCascade (pure combinational subtree in NBA)
        // ------------------------------------------------------------------
        if (!hasPublicMemWrite && singleTrigChain) {
            bool pureNoDly = true;
            size_t totalStmts = 0;
            for (const size_t sidx : subSites) {
                AstCFunc* const fj = sites[sidx].m_calleep;
                if (fj->name().find("_nba_sequent__") == string::npos
                    || !isPureEpochTree(fj, false, false)) {
                    pureNoDly = false;
                    break;
                }
                for (AstNode* sp = fj->stmtsp(); sp; sp = sp->nextp()) ++totalStmts;
            }
            if (pureNoDly && (subSites.size() >= 2 || totalStmts >= 32)) {
                std::vector<AstVarScope*> extInputs;
                std::unordered_set<AstVarScope*> extSet;
                int extBits = 0;
                std::unordered_map<AstVarScope*, DisjointBits> availRanges;
                bool extOk = true;

                std::function<void(AstNode*, bool)> checkExtStmt = [&](AstNode* sp,
                                                                       bool unconditional) {
                    if (!extOk || VN_IS(sp, Comment) || VN_IS(sp, CReset)) return;
                    const auto checkReadRef = [&](const AstVarRef* r) {
                        if (!extOk) return;
                        AstVarScope* const rv = r->varScopep();
                        if (isConstPoolVar(rv)) return;
                        if (!isSubScopeOf(rv->scopep(), S)) {
                            if (!comparableInput(rv)) {
                                extOk = false;
                                return;
                            }
                            if (extSet.insert(rv).second) {
                                extInputs.push_back(rv);
                                extBits += rv->width();
                                if (extInputs.size() > 8 || extBits > 256) extOk = false;
                            }
                            return;
                        }
                        const BitRange rr = epochRefRange(r);
                        if (!availRanges[rv].coversIntersection(rr, hotWriteBits[rv])) {
                            extOk = false;
                        }
                    };
                    if (AstIf* const ifp = VN_CAST(sp, If)) {
                        ifp->condp()->foreach(checkReadRef);
                        for (AstNode* tp = ifp->thensp(); tp; tp = tp->nextp()) {
                            checkExtStmt(tp, false);
                        }
                        for (AstNode* ep = ifp->elsesp(); ep; ep = ep->nextp()) {
                            checkExtStmt(ep, false);
                        }
                        if (unconditional && ifp->thensp() && ifp->elsesp()) {
                            for (const auto& kv : collectGuaranteedDefs(ifp)) {
                                for (const BitRange& seg : kv.second.m_segs) {
                                    availRanges[kv.first].add(seg);
                                }
                            }
                        }
                        return;
                    }
                    AstNodeAssign* const ap = VN_CAST(sp, NodeAssign);
                    if (!ap) {
                        extOk = false;
                        return;
                    }
                    ap->rhsp()->foreach(checkReadRef);
                    ap->lhsp()->foreach([&](const AstVarRef* r) {
                        if (!extOk) return;
                        if (r->access().isReadOnly()) checkReadRef(r);
                    });
                    if (unconditional) {
                        AstVarScope* lv = nullptr;
                        BitRange lr{0, 0};
                        if (extractFixedLhsSlice(ap->lhsp(), lv, lr, nullptr, true)) {
                            availRanges[lv].add(lr);
                        }
                    }
                };
                for (const size_t sidx : subSites) {
                    for (AstNode* sp = sites[sidx].m_calleep->stmtsp(); sp; sp = sp->nextp()) {
                        checkExtStmt(sp, true);
                    }
                }
                if (extOk && !extInputs.empty()) {
                    ExtKeyedSpec spec;
                    spec.m_scopep = S;
                    spec.m_stageSites = subSites;
                    spec.m_extInputs = std::move(extInputs);
                    extKeyedByScope.emplace(S, std::move(spec));
                    UINFO(4, "ClkSkipEpoch MATCH ExtKeyedCascade " << S->name()
                                                                  << " stages=" << subSites.size()
                                                                  << " extIn=" << spec.m_extInputs.size()
                                                                  << " stmts=" << totalStmts << endl);
                    claimSubtree();
                    matched = true;
                }
            }
        }
        if (matched) continue;

        // ------------------------------------------------------------------
        // Try Family A: TwoStepSeq (1-cycle registered-read memory / bank)
        // ------------------------------------------------------------------
        bool allSubPureSeq = singleTrigChain;
        for (const size_t sidx : subSites) {
            if (!allSubPureSeq) break;
            AstCFunc* const fp = sites[sidx].m_calleep;
            if (fp->scopep() != S || fp->name().find("_nba_sequent__") == string::npos
                || !isPureEpochTree(fp, true, false)) {
                allSubPureSeq = false;
            }
        }
        if (allSubPureSeq) {
            std::unordered_set<const AstCFunc*> scopeFuncSet;
            for (const size_t sidx : subSites) scopeFuncSet.insert(sites[sidx].m_calleep);
            std::unordered_set<AstVarScope*> staging;
            for (const size_t sidx : subSites) {
                sites[sidx].m_calleep->foreach([&](const AstVarRef* r) {
                    AstVarScope* const v = r->varScopep();
                    if (!v || v->scopep() != S || pinnedExtWrite.count(v)) return;
                    if (v->varp()->name().rfind("__Vdlyv", 0) != 0) return;
                    const auto it = allReferencingFuncs.find(v);
                    if (it == allReferencingFuncs.end()) return;
                    bool onlyScope = true;
                    for (const AstCFunc* rfp : it->second) {
                        if (!scopeFuncSet.count(rfp)) onlyScope = false;
                    }
                    if (onlyScope) staging.insert(v);
                });
            }

            // Candidate reset expressions (1-bit external) + nullptr (no reset),
            // and candidate external request expressions (fixed slice or whole var <= 64b).
            std::vector<const AstNodeExpr*> rstCands;
            std::vector<const AstNodeExpr*> reqExprCands;
            const auto addRstCand = [&](const AstNodeExpr* ep) {
                for (const auto* r : rstCands) {
                    if (r && r->sameTree(ep)) return;
                }
                rstCands.push_back(ep);
            };
            const auto addReqCand = [&](const AstNodeExpr* ep) {
                for (const auto* q : reqExprCands) {
                    if (equivFixedExpr(q, ep)) return;
                }
                reqExprCands.push_back(ep);
            };

            for (const size_t sidx : subSites) {
                AstCFunc* const fp = sites[sidx].m_calleep;
                for (AstNode* sp = fp->stmtsp(); sp; sp = sp->nextp()) {
                    if (const AstIf* const ifp = VN_CAST(sp, If)) {
                        if (ifp->condp()->width() == 1) {
                            bool extOnly = true, anyVar = false;
                            ifp->condp()->foreach([&](const AstVarRef* r) {
                                anyVar = true;
                                if (!r->varScopep() || r->varScopep()->scopep() == S) {
                                    extOnly = false;
                                }
                            });
                            if (extOnly && anyVar) addRstCand(ifp->condp());
                        }
                    }
                    if (const AstNodeAssign* const ap = VN_CAST(sp, NodeAssign)) {
                        if (const AstCond* const cp = VN_CAST(ap->rhsp(), Cond)) {
                            if (cp->condp()->width() == 1) {
                                bool extOnly = true, anyVar = false;
                                cp->condp()->foreach([&](const AstVarRef* r) {
                                    anyVar = true;
                                    if (!r->varScopep() || r->varScopep()->scopep() == S) {
                                        extOnly = false;
                                    }
                                });
                                if (extOnly && anyVar) addRstCand(cp->condp());
                            }
                        }
                    }
                }
                fp->foreach([&](const AstSel* selp) {
                    const AstVarRef* const vrp = VN_CAST(selp->fromp(), VarRef);
                    if (!vrp || !vrp->varScopep() || vrp->varScopep()->scopep() == S) return;
                    if (vrp->access().isReadOrRW() && BitRange::fixedSelect(selp)
                        && selp->width() <= 64 && comparableInput(vrp->varScopep())) {
                        addReqCand(selp);
                    }
                });
                fp->foreach([&](const AstVarRef* r) {
                    AstVarScope* const rv = r->varScopep();
                    if (!rv || rv->scopep() == S || !r->access().isReadOrRW()) return;
                    if (comparableInput(rv) && rv->width() <= 64) addReqCand(r);
                });
            }
            rstCands.push_back(nullptr);

            for (const AstNodeExpr* const rstCondp : rstCands) {
                if (matched) break;
                // Public unpacked memory (e.g. tc_sram TB preload) requires an explicit reset
                // condition so preload during reset always resynchronizes on reset release.
                if (hasPublicMemWrite && !rstCondp) continue;
                for (const AstNodeExpr* const reqExprp : reqExprCands) {
                    if (rstCondp && rstCondp->sameTree(reqExprp)) continue;

                    std::vector<const AstNodeExpr*> trues;
                    if (rstCondp) trues.push_back(rstCondp);
                    std::vector<const AstNodeExpr*> falses{reqExprp};
                    std::unordered_map<AstVarScope*, const AstNodeExpr*> subst;
                    std::vector<AstNodeExpr*> ownedFolded;

                    std::unordered_map<AstVarScope*, DisjointBits> stage2BitsWritten;
                    std::vector<std::tuple<AstVarScope*, BitRange, const AstNodeExpr*>>
                        stage2Assigns;
                    std::unordered_set<AstVarScope*> stage1SelfHeld;
                    bool ok = true;

                    std::function<void(AstNode*)> walkTwoStep = [&](AstNode* listp) {
                        for (AstNode* np = listp; np && ok; np = np->nextp()) {
                            if (VN_IS(np, Comment) || VN_IS(np, CReset)) continue;
                            if (AstIf* const ifp = VN_CAST(np, If)) {
                                AstNodeExpr* const cf
                                    = simplifyExprUnder(ifp->condp(), trues, falses, subst);
                                ownedFolded.push_back(cf);
                                const AstConst* const cc = VN_CAST(cf, Const);
                                if (!cc || cc->num().isFourState()) {
                                    ok = false;
                                    return;
                                }
                                walkTwoStep(cc->isNeqZero() ? ifp->thensp() : ifp->elsesp());
                                continue;
                            }
                            AstNodeAssign* const ap = VN_CAST(np, NodeAssign);
                            if (!ap) {
                                ok = false;
                                return;
                            }
                            AstNodeExpr* const rf
                                = simplifyExprUnder(ap->rhsp(), trues, falses, subst);
                            ownedFolded.push_back(rf);
                            if (AstVarRef* const lvr = VN_CAST(ap->lhsp(), VarRef)) {
                                if (staging.count(lvr->varScopep())) {
                                    if (VN_IS(rf, Const)) subst[lvr->varScopep()] = rf;
                                    else subst.erase(lvr->varScopep());
                                    continue;
                                }
                            }
                            AstVarScope* lv = nullptr;
                            BitRange lr{0, 0};
                            if (extractFixedLhsSlice(ap->lhsp(), lv, lr, &subst)) {
                                if (lv->scopep() != S || staging.count(lv)) {
                                    ok = false;
                                    return;
                                }
                                if (exprEqualsSlice(rf, lv, lr)) {
                                    if (stage2BitsWritten.count(lv)) ok = false;
                                    stage1SelfHeld.insert(lv);
                                    continue;
                                }
                                if (VN_IS(lv->dtypep()->skipRefp(), UnpackArrayDType)
                                    || stage1SelfHeld.count(lv)) {
                                    ok = false;
                                    return;
                                }
                                stage2Assigns.emplace_back(lv, lr, rf);
                                stage2BitsWritten[lv].add(lr);
                                continue;
                            }
                            if (rf->sameTree(ap->lhsp())) {
                                ap->lhsp()->foreach([&](const AstVarRef* r) {
                                    if (r->varScopep()->scopep() != S) ok = false;
                                });
                                continue;
                            }
                            ok = false;
                        }
                    };
                    for (const size_t sidx : subSites) {
                        if (!ok) break;
                        walkTwoStep(sites[sidx].m_calleep->stmtsp());
                    }

                    if (ok && !stage2Assigns.empty()) {
                        // Every stage-2 variable must have all [0..width-1] bits written.
                        for (const auto& kv : stage2BitsWritten) {
                            for (int b = 0; b < kv.first->width(); ++b) {
                                if (!kv.second.coversBit(b)) {
                                    ok = false;
                                    break;
                                }
                            }
                        }
                        std::unordered_map<AstVarScope*, DisjointBits> seenStage2;
                        std::unordered_set<AstVarScope*> q1Read;
                        for (const auto& tup : stage2Assigns) {
                            AstVarScope* const lv = std::get<0>(tup);
                            const BitRange& lr = std::get<1>(tup);
                            const AstNodeExpr* const rfp = std::get<2>(tup);
                            rfp->foreach([&](const AstVarRef* r) {
                                if (!ok) return;
                                AstVarScope* const rv = r->varScopep();
                                if (isConstPoolVar(rv)) return;
                                if (!rv || rv->scopep() != S || staging.count(rv)) {
                                    ok = false;
                                    return;
                                }
                                if (stage2BitsWritten.count(rv)) {
                                    const BitRange rr = epochRefRange(r);
                                    for (int b = rr.m_lsb; b < rr.m_lsb + rr.m_width; ++b) {
                                        if (!seenStage2[rv].coversBit(b)) {
                                            ok = false;
                                            break;
                                        }
                                    }
                                } else {
                                    q1Read.insert(rv);
                                }
                            });
                            seenStage2[lv].add(lr);
                        }
                        if (q1Read.empty()) ok = false;
                    } else {
                        ok = false;
                    }

                    for (AstNodeExpr* const ep : ownedFolded) ep->deleteTree();
                    if (ok) {
                        UINFO(4, "ClkSkipEpoch MATCH TwoStepSeq " << S->name()
                                                                  << " stages=" << subSites.size()
                                                                  << endl);
                        TwoStepSpec spec;
                        spec.m_scopep = S;
                        spec.m_stageSites = subSites;
                        spec.m_rstCondp = rstCondp;
                        spec.m_reqExprp = reqExprp;
                        twoStepBySite.emplace(subSites[0], std::move(spec));
                        claimSubtree();
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (matched) continue;

        // ------------------------------------------------------------------
        // Try Family C: MutualFixedPoint (iterative sequential+comb engine)
        // ------------------------------------------------------------------
        bool allOnSelf = true;
        for (const size_t sidx : subSites) {
            if (sites[sidx].m_calleep->scopep() != S) allOnSelf = false;
        }
        if (!hasPublicMemWrite && allOnSelf && subSites.size() >= 3) {
            std::vector<size_t> pureSeq, extSeq, pureComb;
            size_t heavyNodes = 0;
            bool mfpOk = true;

            for (const size_t sidx : subSites) {
                AstCFunc* const fp = sites[sidx].m_calleep;
                bool hasExtRead = false;
                bool hasStop = false;
                fp->foreach([&](const AstNode* n) {
                    if (VN_IS(n, Stop)) hasStop = true;
                    if (const AstVarRef* const r = VN_CAST(n, VarRef)) {
                        if (r->access().isReadOrRW() && r->varScopep()
                            && !isConstPoolVar(r->varScopep())
                            && r->varScopep()->scopep() != S) {
                            hasExtRead = true;
                        }
                    }
                });
                const bool isComb = fp->name().find("_nba_comb__") != string::npos;
                const bool isSeq = fp->name().find("_nba_sequent__") != string::npos;
                if (isComb) {
                    if (hasExtRead || hasStop || !isPureEpochTree(fp, false, false)) {
                        mfpOk = false;
                        break;
                    }
                    pureComb.push_back(sidx);
                    heavyNodes += fp->nodeCount();
                } else if (isSeq) {
                    if (!hasExtRead && !hasStop && isPureEpochTree(fp, true, false)) {
                        pureSeq.push_back(sidx);
                        heavyNodes += fp->nodeCount();
                    } else if (isPureEpochTree(fp, true, true)) {
                        extSeq.push_back(sidx);
                    } else {
                        mfpOk = false;
                        break;
                    }
                } else {
                    mfpOk = false;
                    break;
                }
            }

            if (mfpOk && !pureSeq.empty() && !extSeq.empty() && !pureComb.empty()
                && heavyNodes >= 200) {
                // Partition pureSeq into primary run (same trigger/ifp) + optional trailing
                // commit-only calls (`dst = src`).
                std::vector<size_t> primSeq, trailSeq;
                std::vector<std::pair<AstVarScope*, AstVarScope*>> trailCommits;
                primSeq.push_back(pureSeq[0]);
                size_t psIdx = 1;
                while (psIdx < pureSeq.size()
                       && sites[pureSeq[psIdx]].m_ifp == sites[pureSeq[0]].m_ifp) {
                    primSeq.push_back(pureSeq[psIdx]);
                    ++psIdx;
                }
                while (psIdx < pureSeq.size()) {
                    AstCFunc* const tfp = sites[pureSeq[psIdx]].m_calleep;
                    // Must be simple scalar commit(s) dst = src in S.
                    int assigns = 0;
                    for (AstNode* sp = tfp->stmtsp(); sp; sp = sp->nextp()) {
                        if (VN_IS(sp, Comment) || VN_IS(sp, CReset)) continue;
                        const AstNodeAssign* const ap = VN_CAST(sp, NodeAssign);
                        const AstVarRef* const lvr = ap ? VN_CAST(ap->lhsp(), VarRef) : nullptr;
                        const AstVarRef* const rvr = ap ? VN_CAST(ap->rhsp(), VarRef) : nullptr;
                        if (!lvr || !rvr || lvr->varScopep()->scopep() != S
                            || rvr->varScopep()->scopep() != S
                            || !comparableInput(lvr->varScopep())
                            || !comparableInput(rvr->varScopep())) {
                            mfpOk = false;
                            break;
                        }
                        trailCommits.emplace_back(lvr->varScopep(), rvr->varScopep());
                        ++assigns;
                    }
                    if (!mfpOk || assigns == 0) {
                        mfpOk = false;
                        break;
                    }
                    trailSeq.push_back(pureSeq[psIdx]);
                    ++psIdx;
                }
                // All pureComb calls of S must share one trigger AstIf.
                for (size_t i = 1; i < pureComb.size(); ++i) {
                    if (sites[pureComb[i]].m_ifp != sites[pureComb[0]].m_ifp) mfpOk = false;
                }
                // Primary seq calls must precede extSeq calls in _eval_nba order, and comb calls
                // must follow extSeq calls so extSeq dirtying reaches comb in the same NBA pass.
                for (const size_t eidx : extSeq) {
                    if (eidx < primSeq.back() || eidx > pureComb.front()) mfpOk = false;
                }

                // Collect persistent comparable writes of primSeq, pureComb, and extSeq.
                std::set<AstVarScope*> seqWSet, combWSet;
                for (const size_t sidx : primSeq) {
                    AstCFunc* const fp = sites[sidx].m_calleep;
                    const auto stg = computeStagingTemps(fp, S);
                    fp->foreach([&](const AstVarRef* r) {
                        if (!r->access().isWriteOrRW()) return;
                        AstVarScope* const v = r->varScopep();
                        if (stg.count(v)) return;
                        if (!comparableInput(v)) mfpOk = false;
                        else seqWSet.insert(v);
                    });
                }
                for (const size_t sidx : pureComb) {
                    AstCFunc* const fp = sites[sidx].m_calleep;
                    const auto stg = computeStagingTemps(fp, S);
                    fp->foreach([&](const AstVarRef* r) {
                        if (!r->access().isWriteOrRW()) return;
                        AstVarScope* const v = r->varScopep();
                        if (stg.count(v)) return;
                        if (!comparableInput(v)) mfpOk = false;
                        else combWSet.insert(v);
                    });
                }
                // Exclude trailing-commit source staging vars (like __Vdly__held_result_q) from
                // seqWSet only if we explicitly check `dst == src` in trailCommits! Keeping ONLY
                // non-dly vars in seqWSet + checking `dst == src` matches g6lc_max_groups.py!
                for (const auto& tc : trailCommits) seqWSet.erase(tc.second);

                std::vector<ExtSeqSplitInfo> extInfos;
                for (const size_t eidx : extSeq) {
                    if (!mfpOk) break;
                    AstCFunc* const efp = sites[eidx].m_calleep;
                    const auto stg = computeStagingTemps(efp, S);
                    std::vector<AstNode*> stmts;
                    for (AstNode* sp = efp->stmtsp(); sp; sp = sp->nextp()) stmts.push_back(sp);
                    int splitAfter = -1;
                    for (int i = 0; i < static_cast<int>(stmts.size()); ++i) {
                        bool mustStayInPre = VN_IS(stmts[i], AssignPre)
                                             || VN_IS(stmts[i], AssignDly)
                                             || VN_IS(stmts[i], AssignPost);
                        stmts[i]->foreach([&](const AstNode* n) {
                            if (VN_IS(n, Stop)) mustStayInPre = true;
                            if (const AstVarRef* const r = VN_CAST(n, VarRef)) {
                                AstVarScope* const v = r->varScopep();
                                if (isConstPoolVar(v)) return;
                                if (stg.count(v) || v->scopep() != S) mustStayInPre = true;
                            }
                        });
                        if (mustStayInPre) splitAfter = i;
                    }

                    ExtSeqSplitInfo info;
                    info.m_siteIdx = eidx;
                    const int preEnd = (splitAfter >= 0) ? (splitAfter + 1)
                                                         : static_cast<int>(stmts.size());
                    std::set<AstVarScope*> preWSet;
                    for (int i = 0; i < preEnd; ++i) {
                        stmts[i]->foreach([&](const AstVarRef* r) {
                            if (!r->access().isWriteOrRW()) return;
                            AstVarScope* const v = r->varScopep();
                            if (stg.count(v)) return;
                            if (!comparableInput(v)) mfpOk = false;
                            else preWSet.insert(v);
                        });
                    }
                    // Check if tail [preEnd..end) is pure and reads only preWSet (or own writes).
                    bool canSplitTail = mfpOk && (static_cast<int>(stmts.size()) - preEnd >= 8);
                    std::set<AstVarScope*> tailWSet;
                    if (canSplitTail) {
                        std::unordered_map<AstVarScope*, DisjointBits> avail;
                        for (AstVarScope* const pv : preWSet) {
                            avail[pv].add(BitRange{0, pv->width()});
                        }
                        for (int i = preEnd; i < static_cast<int>(stmts.size()) && canSplitTail;
                             ++i) {
                            if (!isPureEpochTree(stmts[i], false, false)) {
                                canSplitTail = false;
                                break;
                            }
                            if (AstNodeAssign* const ap = VN_CAST(stmts[i], NodeAssign)) {
                                ap->rhsp()->foreach([&](const AstVarRef* r) {
                                    AstVarScope* const rv = r->varScopep();
                                    if (isConstPoolVar(rv)) return;
                                    if (rv->scopep() != S
                                        || !avail[rv].coversIntersection(epochRefRange(r),
                                                                         hotWriteBits[rv])) {
                                        canSplitTail = false;
                                    }
                                });
                                ap->lhsp()->foreach([&](const AstVarRef* r) {
                                    AstVarScope* const v = r->varScopep();
                                    if (r->access().isWriteOrRW()) {
                                        if (!comparableInput(v) || preWSet.count(v)) {
                                            canSplitTail = false;
                                        } else {
                                            tailWSet.insert(v);
                                        }
                                    }
                                });
                                AstVarScope* lv = nullptr;
                                BitRange lr{0, 0};
                                if (extractFixedLhsSlice(ap->lhsp(), lv, lr)) avail[lv].add(lr);
                            } else {
                                // Conservative: if tail has complex branches, ensure all reads are
                                // in avail and all writes are comparable non-preWSet.
                                stmts[i]->foreach([&](const AstVarRef* r) {
                                    AstVarScope* const v = r->varScopep();
                                    if (r->access().isReadOrRW()
                                        && !avail[v].coversIntersection(BitRange::of(r),
                                                                        hotWriteBits[v])) {
                                        canSplitTail = false;
                                    }
                                    if (r->access().isWriteOrRW()) {
                                        if (!comparableInput(v) || preWSet.count(v)) {
                                            canSplitTail = false;
                                        } else {
                                            tailWSet.insert(v);
                                        }
                                    }
                                });
                            }
                        }
                        if (tailWSet.empty()) canSplitTail = false;
                    }
                    if (!canSplitTail) {
                        for (int i = preEnd; i < static_cast<int>(stmts.size()); ++i) {
                            stmts[i]->foreach([&](const AstVarRef* r) {
                                if (!r->access().isWriteOrRW()) return;
                                AstVarScope* const v = r->varScopep();
                                if (stg.count(v)) return;
                                if (!comparableInput(v)) mfpOk = false;
                                else preWSet.insert(v);
                            });
                        }
                    } else {
                        info.m_tailStmts.assign(stmts.begin() + preEnd, stmts.end());
                        info.m_tailWrites.assign(tailWSet.begin(), tailWSet.end());
                    }
                    if (preWSet.empty()) mfpOk = false;
                    info.m_preWrites.assign(preWSet.begin(), preWSet.end());
                    extInfos.push_back(std::move(info));
                }

                if (mfpOk && !seqWSet.empty() && !combWSet.empty()) {
                    UINFO(4, "ClkSkipEpoch MATCH MutualFp " << S->name()
                                                            << " prim=" << primSeq.size()
                                                            << " ext=" << extInfos.size()
                                                            << " comb=" << pureComb.size() << endl);
                    auto sortByName = [](std::vector<AstVarScope*>& vec) {
                        std::sort(vec.begin(), vec.end(), [](AstVarScope* a, AstVarScope* b) {
                            return a->varp()->name() < b->varp()->name();
                        });
                    };
                    MutualFpSpec spec;
                    spec.m_scopep = S;
                    spec.m_primarySeqSites = std::move(primSeq);
                    spec.m_trailingSeqSites = std::move(trailSeq);
                    spec.m_trailingCommits = std::move(trailCommits);
                    spec.m_extSites = std::move(extInfos);
                    spec.m_combSites = std::move(pureComb);
                    spec.m_seqWrites.assign(seqWSet.begin(), seqWSet.end());
                    spec.m_combWrites.assign(combWSet.begin(), combWSet.end());
                    sortByName(spec.m_seqWrites);
                    sortByName(spec.m_combWrites);
                    for (auto& ei : spec.m_extSites) {
                        sortByName(ei.m_preWrites);
                        sortByName(ei.m_tailWrites);
                    }
                    mutualFpByScope.emplace(S, std::move(spec));
                    claimSubtree();
                } else {
                    UINFO(4, "  C mfpFailInner " << S->name() << " mfpOk=" << mfpOk
                                                 << " seqW=" << seqWSet.size()
                                                 << " combW=" << combWSet.size() << endl);
                }
            } else {
                UINFO(4, "  C mfpFailOuter " << S->name() << " mfpOk=" << mfpOk
                                             << " pSeq=" << pureSeq.size()
                                             << " eSeq=" << extSeq.size()
                                             << " pComb=" << pureComb.size()
                                             << " nodes=" << heavyNodes << endl);
            }
        }
    }

    if (twoStepBySite.empty() && pipeHoldByScope.empty() && extKeyedByScope.empty()
        && mutualFpByScope.empty()) {
        return;
    }

    // ----------------------------------------------------------------------
    // Cold invalidation subscription & mask allocation helpers
    // ----------------------------------------------------------------------
    size_t maskSeqId = 0;
    size_t snapSeqId = 0;
    size_t helperSeqId = 0;
    size_t statGroups = 0;
    size_t statScopes = 0;
    size_t statGuardedCalls = 0;
    std::map<AstCFunc*, std::vector<AstVarScope*>> coldResets;

    const auto allocMask = [&](const string& tag) {
        AstVarScope* const vscp
            = scopeTopp->createTemp("__Vclkskip_ep_" + tag + cvtToStr(maskSeqId++), 64);
        vscp->trace(false);
        vscp->varp()->trace(false);
        vscp->varp()->noSubst(true);
        staticInitp->addInitsp(new AstAssign{
            topFlp, new AstVarRef{topFlp, vscp, VAccess::WRITE}, epochU64Const(topFlp, 0ULL)});
        return vscp;
    };

    const auto allocSnapLike = [&](AstVarScope* protoVscp) {
        AstVarScope* const vscp = scopeTopp->createTempLike(
            "__Vclkskip_ep_s" + cvtToStr(snapSeqId++), protoVscp);
        vscp->trace(false);
        vscp->varp()->trace(false);
        vscp->varp()->noSubst(true);
        return vscp;
    };

    const auto subscribeColdForScope = [&](AstScope* rootScopep, AstVarScope* maskVscp) {
        for (AstVarScope* const vscp : collectSubtreeVars(rootScopep)) {
            const auto it = coldWriterFuncs.find(vscp);
            if (it == coldWriterFuncs.end()) continue;
            for (AstCFunc* const cfp : it->second) {
                auto& vec = coldResets[cfp];
                if (std::find(vec.begin(), vec.end(), maskVscp) == vec.end()) {
                    vec.push_back(maskVscp);
                }
            }
        }
    };

    const auto sameRstCond = [](const AstNodeExpr* a, const AstNodeExpr* b) {
        if (!a && !b) return true;
        if (!a || !b) return false;
        return a->sameTree(b);
    };

    // ----------------------------------------------------------------------
    // 1. Emit Family A: TwoStepSeq contiguous groups
    // ----------------------------------------------------------------------
    {
        std::unordered_set<AstScope*> emittedTwoStep;
        for (size_t i = 0; i < sites.size(); ++i) {
            const auto it0 = twoStepBySite.find(i);
            if (it0 == twoStepBySite.end() || emittedTwoStep.count(it0->second.m_scopep)) continue;
            const TwoStepSpec* const t0 = &it0->second;
            const size_t M = t0->m_stageSites.size();
            std::vector<const TwoStepSpec*> batch{t0};

            size_t j = i + 1;
            while (j < sites.size() && batch.size() < 64) {
                const auto itj = twoStepBySite.find(j);
                if (itj == twoStepBySite.end() || emittedTwoStep.count(itj->second.m_scopep)) {
                    break;
                }
                const TwoStepSpec* const tj = &itj->second;
                if (tj->m_stageSites.size() != M || !sameRstCond(tj->m_rstCondp, t0->m_rstCondp)) {
                    break;
                }
                bool allAdj = true;
                for (size_t st = 0; st < M; ++st) {
                    const size_t prevIdx = batch.back()->m_stageSites[st];
                    const size_t curIdx = tj->m_stageSites[st];
                    if (curIdx != prevIdx + 1 || sites[curIdx].m_ifp != sites[prevIdx].m_ifp
                        || sites[prevIdx].m_stmtp->nextp() != sites[curIdx].m_stmtp) {
                        allAdj = false;
                        break;
                    }
                }
                if (!allAdj) break;
                batch.push_back(tj);
                ++j;
            }

            const size_t N = batch.size();
            const uint64_t allOnes = lowOnesMask(N);
            AstVarScope* const cleanMaskp = allocMask("sram_cln");
            AstVarScope* const reqMaskp = allocMask("sram_req");
            AstVarScope* const runMaskp = allocMask("sram_run");
            for (const TwoStepSpec* sp : batch) {
                emittedTwoStep.insert(sp->m_scopep);
                subscribeColdForScope(sp->m_scopep, cleanMaskp);
            }

            FileLine* const flp = sites[t0->m_stageSites[0]].m_stmtp->fileline();
            AstNodeExpr* reqOrp = nullptr;
            for (size_t k = 0; k < N; ++k) {
                AstNodeExpr* const termp
                    = bitExprToU64At(flp, cloneReadExpr(batch[k]->m_reqExprp), k);
                reqOrp = reqOrp ? static_cast<AstNodeExpr*>(new AstOr{flp, reqOrp, termp}) : termp;
            }

            AstNode* replp = nullptr;
            addList(replp,
                    new AstAssign{flp, new AstVarRef{flp, reqMaskp, VAccess::WRITE}, reqOrp});

            AstNodeExpr* const dirtyMaskExpr = new AstOr{
                flp,
                new AstAnd{flp, new AstNot{flp, new AstVarRef{flp, cleanMaskp, VAccess::READ}},
                           epochU64Const(flp, allOnes)},
                new AstVarRef{flp, reqMaskp, VAccess::READ}};
            AstNodeExpr* const nextCleanExpr = new AstAnd{
                flp, new AstNot{flp, new AstVarRef{flp, reqMaskp, VAccess::READ}},
                epochU64Const(flp, allOnes)};

            if (t0->m_rstCondp) {
                addList(replp,
                        new AstAssign{
                            flp, new AstVarRef{flp, runMaskp, VAccess::WRITE},
                            new AstCond{flp, toOneBitExpr(flp, cloneReadExpr(t0->m_rstCondp)),
                                        dirtyMaskExpr, epochU64Const(flp, allOnes)}});
                addList(replp,
                        new AstAssign{
                            flp, new AstVarRef{flp, cleanMaskp, VAccess::WRITE},
                            new AstCond{flp, toOneBitExpr(flp, cloneReadExpr(t0->m_rstCondp)),
                                        nextCleanExpr, epochU64Const(flp, 0ULL)}});
            } else {
                addList(replp, new AstAssign{flp, new AstVarRef{flp, runMaskp, VAccess::WRITE},
                                             dirtyMaskExpr});
                addList(replp, new AstAssign{flp, new AstVarRef{flp, cleanMaskp, VAccess::WRITE},
                                             nextCleanExpr});
            }

            AstIf* const outerIfp = new AstIf{
                flp, new AstNeq{flp, new AstVarRef{flp, runMaskp, VAccess::READ},
                                epochU64Const(flp, 0ULL)}};
            addList(replp, outerIfp);
            sites[batch[0]->m_stageSites[0]].m_stmtp->replaceWith(replp);
            for (size_t k = 0; k < N; ++k) {
                AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[0]].m_stmtp;
                if (k > 0) callStmtp->unlinkFrBack();
                if (N == 1) {
                    outerIfp->addThensp(callStmtp);
                } else {
                    outerIfp->addThensp(new AstIf{callStmtp->fileline(),
                                                  testMaskBit(flp, runMaskp, k), callStmtp});
                }
            }

            for (size_t st = 1; st < M; ++st) {
                FileLine* const sflp = sites[batch[0]->m_stageSites[st]].m_stmtp->fileline();
                AstIf* const stIfp = new AstIf{
                    sflp, new AstNeq{sflp, new AstVarRef{sflp, runMaskp, VAccess::READ},
                                     epochU64Const(sflp, 0ULL)}};
                sites[batch[0]->m_stageSites[st]].m_stmtp->replaceWith(stIfp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[st]].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    if (N == 1) {
                        stIfp->addThensp(callStmtp);
                    } else {
                        stIfp->addThensp(new AstIf{callStmtp->fileline(),
                                                   testMaskBit(sflp, runMaskp, k), callStmtp});
                    }
                }
            }

            statGroups += M;
            statScopes += N;
            statGuardedCalls += N * M;
        }
    }

    // ----------------------------------------------------------------------
    // 2. Emit Family B1: PipeHoldCascade groups
    // ----------------------------------------------------------------------
    {
        std::unordered_map<size_t, PipeHoldSpec*> stage0ToPipe;
        for (auto& kv : pipeHoldByScope) stage0ToPipe[kv.second.m_stageSites[0]] = &kv.second;
        std::unordered_set<AstScope*> emittedPipe;

        for (size_t i = 0; i < sites.size(); ++i) {
            const auto it0 = stage0ToPipe.find(i);
            if (it0 == stage0ToPipe.end() || emittedPipe.count(it0->second->m_scopep)) continue;
            PipeHoldSpec* const p0 = it0->second;
            const size_t M = p0->m_stageSites.size();
            std::vector<PipeHoldSpec*> batch{p0};

            size_t j = i + 1;
            while (j < sites.size() && batch.size() < 64) {
                const auto itj = stage0ToPipe.find(j);
                if (itj == stage0ToPipe.end() || emittedPipe.count(itj->second->m_scopep)) break;
                PipeHoldSpec* const pj = itj->second;
                if (pj->m_stageSites.size() != M || !sameRstCond(pj->m_rstCondp, p0->m_rstCondp)) {
                    break;
                }
                bool allStagesAdjacent = true;
                for (size_t st = 0; st < M; ++st) {
                    const size_t prevIdx = batch.back()->m_stageSites[st];
                    const size_t curIdx = pj->m_stageSites[st];
                    if (curIdx != prevIdx + 1 || sites[curIdx].m_ifp != sites[prevIdx].m_ifp
                        || sites[prevIdx].m_stmtp->nextp() != sites[curIdx].m_stmtp) {
                        allStagesAdjacent = false;
                        break;
                    }
                }
                if (!allStagesAdjacent) break;
                batch.push_back(pj);
                ++j;
            }

            const size_t N = batch.size();
            const uint64_t allOnes = lowOnesMask(N);
            AstVarScope* const readyMaskp = allocMask("fp_rdy");
            AstVarScope* const actMaskp = allocMask("fp_act");
            for (PipeHoldSpec* sp : batch) {
                emittedPipe.insert(sp->m_scopep);
                subscribeColdForScope(sp->m_scopep, readyMaskp);
            }

            const auto buildValHoldStmts = [&](FileLine* flp, const PipeHoldSpec* sp) -> AstNode* {
                AstNode* headp = nullptr;
                for (const ValHoldWrite& vw : sp->m_valHolds) {
                    AstNodeExpr* lhsp = new AstVarRef{flp, vw.m_vscp, VAccess::WRITE};
                    if (vw.m_range.m_lsb != 0 || vw.m_range.m_width != vw.m_vscp->width()) {
                        lhsp = new AstSel{flp, lhsp, vw.m_range.m_lsb, vw.m_range.m_width};
                    }
                    AstConst* const cp = new AstConst{flp, vw.m_constVal};
                    cp->dtypeFrom(lhsp);
                    addList(headp, new AstAssign{flp, lhsp, cp});
                }
                return headp;
            };

            // Stage 0 rewrite: compute actMask, guard stage-0 calls with hold fallbacks.
            {
                FileLine* const flp = sites[p0->m_stageSites[0]].m_stmtp->fileline();
                AstNodeExpr* tOrp = nullptr;
                for (size_t k = 0; k < N; ++k) {
                    AstNodeExpr* const termp
                        = bitExprToU64At(flp, cloneReadExpr(batch[k]->m_holdBreakTp), k);
                    tOrp = tOrp ? static_cast<AstNodeExpr*>(new AstOr{flp, tOrp, termp}) : termp;
                }
                AstNodeExpr* const needMaskExpr = new AstOr{
                    flp,
                    new AstAnd{flp, new AstNot{flp, new AstVarRef{flp, readyMaskp, VAccess::READ}},
                               epochU64Const(flp, allOnes)},
                    tOrp};
                AstNodeExpr* const actRhs
                    = p0->m_rstCondp
                          ? static_cast<AstNodeExpr*>(new AstCond{
                                flp, toOneBitExpr(flp, cloneReadExpr(p0->m_rstCondp)),
                                needMaskExpr, epochU64Const(flp, allOnes)})
                          : needMaskExpr;

                AstNode* stage0Replp
                    = new AstAssign{flp, new AstVarRef{flp, actMaskp, VAccess::WRITE}, actRhs};
                AstIf* const outerIfp = new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, actMaskp, VAccess::READ},
                                    epochU64Const(flp, 0ULL)}};
                addList(stage0Replp, outerIfp);
                if (M == 1) {
                    AstNodeExpr* const rdyRhs
                        = p0->m_rstCondp
                              ? static_cast<AstNodeExpr*>(new AstCond{
                                    flp, toOneBitExpr(flp, cloneReadExpr(p0->m_rstCondp)),
                                    epochU64Const(flp, allOnes), epochU64Const(flp, 0ULL)})
                              : epochU64Const(flp, allOnes);
                    addList(stage0Replp,
                            new AstAssign{flp, new AstVarRef{flp, readyMaskp, VAccess::WRITE},
                                          rdyRhs});
                }

                sites[batch[0]->m_stageSites[0]].m_stmtp->replaceWith(stage0Replp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[0]].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    AstNode* const holdThen = buildValHoldStmts(flp, batch[k]);
                    if (N == 1) {
                        outerIfp->addThensp(callStmtp);
                        if (holdThen) outerIfp->addElsesp(holdThen);
                    } else {
                        AstIf* const laneIfp
                            = new AstIf{callStmtp->fileline(), testMaskBit(flp, actMaskp, k),
                                        callStmtp, holdThen};
                        outerIfp->addThensp(laneIfp);
                        if (AstNode* const holdAllIdle = buildValHoldStmts(flp, batch[k])) {
                            outerIfp->addElsesp(holdAllIdle);
                        }
                    }
                }
            }

            // Stages 1..M-1 rewrite: hoist prefix statements unconditionally, guard tail calls.
            for (size_t st = 1; st < M; ++st) {
                FileLine* const flp = sites[batch[0]->m_stageSites[st]].m_stmtp->fileline();
                AstNode* stageReplp = nullptr;
                for (size_t k = 0; k < N; ++k) {
                    for (AstNode* const psp : batch[k]->m_stagePrefixes[st]) {
                        psp->unlinkFrBack();
                        addList(stageReplp, psp);
                    }
                }
                AstIf* const outerIfp = new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, actMaskp, VAccess::READ},
                                    epochU64Const(flp, 0ULL)}};
                AstStmtExpr* const anchorCallStmtp = sites[batch[0]->m_stageSites[st]].m_stmtp;
                AstNode* nextAfterBatchp = sites[batch[N - 1]->m_stageSites[st]].m_stmtp->nextp();
                (void)nextAfterBatchp;
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[st]].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    if (!sites[batch[k]->m_stageSites[st]].m_calleep->stmtsp()) {
                        if (k > 0) VL_DO_DANGLING(callStmtp->deleteTree(), callStmtp);
                        continue;
                    }
                    if (k == 0) {
                        // Defer unlinking k == 0 until replaceWith below!
                    }
                }
                // Build full replacement list before replacing anchorCallStmtp.
                bool anyNonEmptyTail = false;
                for (size_t k = 0; k < N; ++k) {
                    if (sites[batch[k]->m_stageSites[st]].m_calleep->stmtsp()) {
                        anyNonEmptyTail = true;
                        break;
                    }
                }
                if (anyNonEmptyTail) {
                    addList(stageReplp, outerIfp);
                } else {
                    VL_DO_DANGLING(outerIfp->deleteTree(), outerIfp);
                }
                if (st + 1 == M) {
                    AstNodeExpr* const rdyRhs
                        = p0->m_rstCondp
                              ? static_cast<AstNodeExpr*>(new AstCond{
                                    flp, toOneBitExpr(flp, cloneReadExpr(p0->m_rstCondp)),
                                    epochU64Const(flp, allOnes), epochU64Const(flp, 0ULL)})
                              : epochU64Const(flp, allOnes);
                    addList(stageReplp,
                            new AstAssign{flp, new AstVarRef{flp, readyMaskp, VAccess::WRITE},
                                          rdyRhs});
                }
                UASSERT(stageReplp, "empty stage replacement");
                anchorCallStmtp->replaceWith(stageReplp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[st]].m_stmtp;
                    if (!sites[batch[k]->m_stageSites[st]].m_calleep->stmtsp()) {
                        if (k == 0) VL_DO_DANGLING(callStmtp->deleteTree(), callStmtp);
                        continue;
                    }
                    if (N == 1) {
                        outerIfp->addThensp(callStmtp);
                    } else {
                        outerIfp->addThensp(
                            new AstIf{callStmtp->fileline(), testMaskBit(flp, actMaskp, k),
                                      callStmtp});
                    }
                }
            }

            statGroups += M;
            statScopes += N;
            statGuardedCalls += N * M;
        }
    }

    // ----------------------------------------------------------------------
    // 3. Emit Family B2: ExtKeyedCascade groups
    // ----------------------------------------------------------------------
    {
        std::unordered_map<size_t, ExtKeyedSpec*> stage0ToExt;
        for (auto& kv : extKeyedByScope) stage0ToExt[kv.second.m_stageSites[0]] = &kv.second;
        std::unordered_set<AstScope*> emittedExt;

        for (size_t i = 0; i < sites.size(); ++i) {
            const auto it0 = stage0ToExt.find(i);
            if (it0 == stage0ToExt.end() || emittedExt.count(it0->second->m_scopep)) continue;
            ExtKeyedSpec* const e0 = it0->second;
            const size_t M = e0->m_stageSites.size();
            std::vector<ExtKeyedSpec*> batch{e0};

            size_t j = i + 1;
            while (j < sites.size() && batch.size() < 64) {
                const auto itj = stage0ToExt.find(j);
                if (itj == stage0ToExt.end() || emittedExt.count(itj->second->m_scopep)) break;
                ExtKeyedSpec* const ej = itj->second;
                if (ej->m_stageSites.size() != M) break;
                bool allAdj = true;
                for (size_t st = 0; st < M; ++st) {
                    const size_t prevIdx = batch.back()->m_stageSites[st];
                    const size_t curIdx = ej->m_stageSites[st];
                    if (curIdx != prevIdx + 1 || sites[curIdx].m_ifp != sites[prevIdx].m_ifp
                        || sites[prevIdx].m_stmtp->nextp() != sites[curIdx].m_stmtp) {
                        allAdj = false;
                        break;
                    }
                }
                if (!allAdj) break;
                batch.push_back(ej);
                ++j;
            }

            const size_t N = batch.size();
            const uint64_t allOnes = lowOnesMask(N);
            AstVarScope* const validMaskp = allocMask("ext_vld");
            AstVarScope* const actMaskp = allocMask("ext_act");
            std::vector<std::vector<AstVarScope*>> shadows(N);
            for (size_t k = 0; k < N; ++k) {
                emittedExt.insert(batch[k]->m_scopep);
                subscribeColdForScope(batch[k]->m_scopep, validMaskp);
                for (AstVarScope* const inp : batch[k]->m_extInputs) {
                    shadows[k].push_back(allocSnapLike(inp));
                }
            }

            // Stage 0: test external inputs vs shadows, update shadows + run stage 0 on miss.
            {
                FileLine* const flp = sites[batch[0]->m_stageSites[0]].m_stmtp->fileline();
                AstNodeExpr* actOrp = nullptr;
                for (size_t k = 0; k < N; ++k) {
                    AstNodeExpr* diffp = new AstLogNot{flp, testMaskBit(flp, validMaskp, k)};
                    for (size_t m = 0; m < batch[k]->m_extInputs.size(); ++m) {
                        diffp = new AstLogOr{
                            flp, diffp,
                            new AstNeq{flp,
                                       new AstVarRef{flp, batch[k]->m_extInputs[m], VAccess::READ},
                                       new AstVarRef{flp, shadows[k][m], VAccess::READ}}};
                    }
                    AstNodeExpr* const termp = bitExprToU64At(flp, diffp, k);
                    actOrp = actOrp ? static_cast<AstNodeExpr*>(new AstOr{flp, actOrp, termp})
                                    : termp;
                }
                AstNode* stage0Replp
                    = new AstAssign{flp, new AstVarRef{flp, actMaskp, VAccess::WRITE}, actOrp};
                AstIf* const outerIfp = new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, actMaskp, VAccess::READ},
                                    epochU64Const(flp, 0ULL)}};
                addList(stage0Replp, outerIfp);
                if (M == 1) {
                    addList(stage0Replp,
                            new AstAssign{flp, new AstVarRef{flp, validMaskp, VAccess::WRITE},
                                          epochU64Const(flp, allOnes)});
                }
                sites[batch[0]->m_stageSites[0]].m_stmtp->replaceWith(stage0Replp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[0]].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    AstNode* laneBodyp = nullptr;
                    for (size_t m = 0; m < batch[k]->m_extInputs.size(); ++m) {
                        addList(laneBodyp,
                                new AstAssign{flp, new AstVarRef{flp, shadows[k][m], VAccess::WRITE},
                                              new AstVarRef{flp, batch[k]->m_extInputs[m],
                                                            VAccess::READ}});
                    }
                    addList(laneBodyp, callStmtp);
                    if (N == 1) {
                        outerIfp->addThensp(laneBodyp);
                    } else {
                        outerIfp->addThensp(
                            new AstIf{callStmtp->fileline(), testMaskBit(flp, actMaskp, k),
                                      laneBodyp});
                    }
                }
            }

            // Stages 1..M-1: guard calls by actMask, set validMask = allOnes after final stage.
            for (size_t st = 1; st < M; ++st) {
                FileLine* const flp = sites[batch[0]->m_stageSites[st]].m_stmtp->fileline();
                AstIf* const outerIfp = new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, actMaskp, VAccess::READ},
                                    epochU64Const(flp, 0ULL)}};
                sites[batch[0]->m_stageSites[st]].m_stmtp->replaceWith(outerIfp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const callStmtp = sites[batch[k]->m_stageSites[st]].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    if (N == 1) {
                        outerIfp->addThensp(callStmtp);
                    } else {
                        outerIfp->addThensp(
                            new AstIf{callStmtp->fileline(), testMaskBit(flp, actMaskp, k),
                                      callStmtp});
                    }
                }
                if (st + 1 == M) {
                    outerIfp->addNextHere(
                        new AstAssign{flp, new AstVarRef{flp, validMaskp, VAccess::WRITE},
                                      epochU64Const(flp, allOnes)});
                }
            }

            statGroups += M;
            statScopes += N;
            statGuardedCalls += N * M;
        }
    }

    // ----------------------------------------------------------------------
    // 4. Emit Family C: MutualFixedPoint groups
    // ----------------------------------------------------------------------
    {
        std::unordered_map<size_t, MutualFpSpec*> firstPrimToMfp;
        for (auto& kv : mutualFpByScope) {
            firstPrimToMfp[kv.second.m_primarySeqSites.front()] = &kv.second;
        }
        std::unordered_set<AstScope*> emittedMfp;

        for (size_t i = 0; i < sites.size(); ++i) {
            const auto it0 = firstPrimToMfp.find(i);
            if (it0 == firstPrimToMfp.end() || emittedMfp.count(it0->second->m_scopep)) continue;
            MutualFpSpec* const m0 = it0->second;
            std::vector<MutualFpSpec*> batch{m0};

            // Group up to 64 sibling MutualFpSpec scopes whose primarySeq, trailingSeq, extSites,
            // and combSites appear back-to-back in identical order.
            size_t nextStart = m0->m_primarySeqSites.back() + 1;
            while (nextStart < sites.size() && batch.size() < 64) {
                const auto itj = firstPrimToMfp.find(nextStart);
                if (itj == firstPrimToMfp.end() || emittedMfp.count(itj->second->m_scopep)) break;
                MutualFpSpec* const mj = itj->second;
                const MutualFpSpec* const prev = batch.back();
                if (mj->m_primarySeqSites.size() != m0->m_primarySeqSites.size()
                    || mj->m_trailingSeqSites.size() != m0->m_trailingSeqSites.size()
                    || mj->m_extSites.size() != m0->m_extSites.size()
                    || mj->m_combSites.size() != m0->m_combSites.size()
                    || mj->m_seqWrites.size() != m0->m_seqWrites.size()
                    || mj->m_combWrites.size() != m0->m_combWrites.size()) {
                    break;
                }
                bool adj = (sites[prev->m_primarySeqSites.back()].m_stmtp->nextp()
                            == sites[mj->m_primarySeqSites.front()].m_stmtp)
                           && (sites[prev->m_combSites.back()].m_stmtp->nextp()
                               == sites[mj->m_combSites.front()].m_stmtp);
                for (size_t t = 0; t < m0->m_trailingSeqSites.size() && adj; ++t) {
                    if (sites[prev->m_trailingSeqSites[t]].m_stmtp->nextp()
                        != sites[mj->m_trailingSeqSites[t]].m_stmtp) {
                        adj = false;
                    }
                }
                for (size_t e = 0; e < m0->m_extSites.size() && adj; ++e) {
                    if (sites[prev->m_extSites[e].m_siteIdx].m_stmtp->nextp()
                        != sites[mj->m_extSites[e].m_siteIdx].m_stmtp
                        || mj->m_extSites[e].m_tailStmts.empty()
                               != m0->m_extSites[e].m_tailStmts.empty()) {
                        adj = false;
                    }
                }
                if (!adj) break;
                batch.push_back(mj);
                nextStart = mj->m_primarySeqSites.back() + 1;
            }

            const size_t N = batch.size();
            const uint64_t allOnes = lowOnesMask(N);
            AstVarScope* const seqSettledp = allocMask("mfp_seq");
            AstVarScope* const combSettledp = allocMask("mfp_cmb");
            AstVarScope* const extSettledp = allocMask("mfp_ext");
            AstVarScope* const seqRunp = allocMask("mfp_srun");
            AstVarScope* const combRunp = allocMask("mfp_crun");
            for (MutualFpSpec* sp : batch) {
                emittedMfp.insert(sp->m_scopep);
                subscribeColdForScope(sp->m_scopep, seqSettledp);
                subscribeColdForScope(sp->m_scopep, combSettledp);
                subscribeColdForScope(sp->m_scopep, extSettledp);
            }

            // Shared snapshot temps on scopeTopp (lanes execute serially within a group!).
            std::vector<AstVarScope*> seqSnaps, combSnaps;
            for (AstVarScope* const v : m0->m_seqWrites) seqSnaps.push_back(allocSnapLike(v));
            for (AstVarScope* const v : m0->m_combWrites) combSnaps.push_back(allocSnapLike(v));

            const auto buildSaveAndSame = [&](FileLine* flp,
                                              const std::vector<AstVarScope*>& vars,
                                              const std::vector<AstVarScope*>& snaps,
                                              AstNode*& saveStmtsOut) -> AstNodeExpr* {
                saveStmtsOut = nullptr;
                AstNodeExpr* samep = nullptr;
                for (size_t idx = 0; idx < vars.size(); ++idx) {
                    addList(saveStmtsOut,
                            new AstAssign{flp, new AstVarRef{flp, snaps[idx], VAccess::WRITE},
                                          new AstVarRef{flp, vars[idx], VAccess::READ}});
                    AstNodeExpr* const eqp
                        = new AstEq{flp, new AstVarRef{flp, snaps[idx], VAccess::READ},
                                    new AstVarRef{flp, vars[idx], VAccess::READ}};
                    samep = samep ? static_cast<AstNodeExpr*>(new AstLogAnd{flp, samep, eqp})
                                  : eqp;
                }
                return samep ? samep : static_cast<AstNodeExpr*>(epochOneBitConst(flp, true));
            };

            // 4a. Primary pureSeq block -> out-of-line helper so settled path is 3 instructions.
            {
                FileLine* const flp = sites[batch[0]->m_primarySeqSites.front()].m_stmtp->fileline();
                AstCFunc* const seqHelperp = new AstCFunc{
                    flp, "_clkskip_epoch_seq__" + cvtToStr(helperSeqId++), scopeTopp, ""};
                seqHelperp->dontCombine(true);
                seqHelperp->isStatic(false);
                seqHelperp->isLoose(true);
                seqHelperp->isConst(false);
                seqHelperp->declPrivate(true);
                scopeTopp->addBlocksp(seqHelperp);

                AstNode* anchorStmtp = sites[batch[0]->m_primarySeqSites.front()].m_stmtp;
                AstNode* inlineFastp = new AstAssign{
                    flp, new AstVarRef{flp, seqRunp, VAccess::WRITE},
                    new AstAnd{flp,
                               new AstNot{flp, new AstVarRef{flp, seqSettledp, VAccess::READ}},
                               epochU64Const(flp, allOnes)}};
                AstCCall* const hCallp = new AstCCall{flp, seqHelperp};
                hCallp->dtypeSetVoid();
                AstIf* const fastIfp = new AstIf{
                    flp,
                    new AstNeq{flp, new AstVarRef{flp, seqRunp, VAccess::READ},
                               epochU64Const(flp, 0ULL)},
                    hCallp->makeStmt()};
                fastIfp->branchPred(VBranchPred::BP_UNLIKELY);
                addList(inlineFastp, fastIfp);
                anchorStmtp->replaceWith(inlineFastp);

                for (size_t k = 0; k < N; ++k) {
                    AstNode* savep = nullptr;
                    AstNodeExpr* samep
                        = buildSaveAndSame(flp, batch[k]->m_seqWrites, seqSnaps, savep);
                    for (const auto& tc : batch[k]->m_trailingCommits) {
                        samep = new AstLogAnd{
                            flp, samep,
                            new AstEq{flp, new AstVarRef{flp, tc.first, VAccess::READ},
                                      new AstVarRef{flp, tc.second, VAccess::READ}}};
                    }
                    AstNode* laneBodyp = savep;
                    for (size_t c = 0; c < batch[k]->m_primarySeqSites.size(); ++c) {
                        AstStmtExpr* const cs = sites[batch[k]->m_primarySeqSites[c]].m_stmtp;
                        if (!(k == 0 && c == 0)) cs->unlinkFrBack();
                        addList(laneBodyp, cs);
                    }
                    const uint64_t bitK = uint64_t{1} << k;
                    AstIf* const settleIfp = new AstIf{
                        flp, samep,
                        new AstAssign{
                            flp, new AstVarRef{flp, seqSettledp, VAccess::WRITE},
                            new AstOr{flp, new AstVarRef{flp, seqSettledp, VAccess::READ},
                                      epochU64Const(flp, bitK)}},
                        new AstAssign{
                            flp, new AstVarRef{flp, combSettledp, VAccess::WRITE},
                            new AstAnd{flp, new AstVarRef{flp, combSettledp, VAccess::READ},
                                       epochU64Const(flp, ~bitK)}}};
                    addList(laneBodyp, settleIfp);
                    if (N == 1) {
                        seqHelperp->addStmtsp(laneBodyp);
                    } else {
                        seqHelperp->addStmtsp(new AstIf{flp, testMaskBit(flp, seqRunp, k), laneBodyp});
                    }
                    statGuardedCalls += batch[k]->m_primarySeqSites.size();
                }
            }

            // 4b. Trailing commit-only pureSeq blocks (guarded by seqRunp).
            for (size_t t = 0; t < m0->m_trailingSeqSites.size(); ++t) {
                FileLine* const flp = sites[batch[0]->m_trailingSeqSites[t]].m_stmtp->fileline();
                AstIf* const outerIfp = new AstIf{
                    flp, new AstNeq{flp, new AstVarRef{flp, seqRunp, VAccess::READ},
                                    epochU64Const(flp, 0ULL)}};
                outerIfp->branchPred(VBranchPred::BP_UNLIKELY);
                sites[batch[0]->m_trailingSeqSites[t]].m_stmtp->replaceWith(outerIfp);
                for (size_t k = 0; k < N; ++k) {
                    AstStmtExpr* const cs = sites[batch[k]->m_trailingSeqSites[t]].m_stmtp;
                    if (k > 0) cs->unlinkFrBack();
                    if (N == 1) {
                        outerIfp->addThensp(cs);
                    } else {
                        outerIfp->addThensp(new AstIf{flp, testMaskBit(flp, seqRunp, k), cs});
                    }
                    ++statGuardedCalls;
                }
            }

            // 4c. External-facing sequential blocks (change-detect + optional split pureTail).
            for (size_t e = 0; e < m0->m_extSites.size(); ++e) {
                FileLine* const flp = sites[batch[0]->m_extSites[e].m_siteIdx].m_stmtp->fileline();
                const bool hasTail = !m0->m_extSites[e].m_tailStmts.empty();
                size_t maxPre = 0, maxTail = 0;
                for (size_t k = 0; k < N; ++k) {
                    maxPre = std::max(maxPre, batch[k]->m_extSites[e].m_preWrites.size());
                    maxTail = std::max(maxTail, batch[k]->m_extSites[e].m_tailWrites.size());
                }
                // Allocate per-slot pre/tail snap temps keyed by prototype var per lane when
                // widths match across sibling instances (always true for same-module instances;
                // fall back to per-lane snap allocation to handle heterogeneous widths safely).
                AstNode* blockReplp = nullptr;
                sites[batch[0]->m_extSites[e].m_siteIdx].m_stmtp->replaceWith(
                    new AstComment{flp, "clkskip-epoch-ext"});
                AstNode* const placeholderp
                    = sites[batch[0]->m_extSites[e].m_siteIdx].m_stmtp;  // unlinked below

                for (size_t k = 0; k < N; ++k) {
                    ExtSeqSplitInfo& ei = batch[k]->m_extSites[e];
                    AstStmtExpr* const callStmtp = sites[ei.m_siteIdx].m_stmtp;
                    if (k > 0) callStmtp->unlinkFrBack();
                    const uint64_t bitK = uint64_t{1} << k;

                    std::vector<AstVarScope*> preSnaps;
                    for (AstVarScope* const pv : ei.m_preWrites) preSnaps.push_back(allocSnapLike(pv));
                    AstNode* preSavep = nullptr;
                    AstNodeExpr* preSamep = buildSaveAndSame(flp, ei.m_preWrites, preSnaps, preSavep);

                    AstNode* laneStmts = preSavep;
                    addList(laneStmts, callStmtp);

                    if (hasTail && !ei.m_tailStmts.empty()) {
                        // Move ei.m_tailStmts into a new combinable AstCFunc on batch[k]->m_scopep.
                        AstCFunc* const tailFuncp = new AstCFunc{
                            flp, "_clkskip_ep_exttail__" + cvtToStr(e), batch[k]->m_scopep, ""};
                        tailFuncp->isStatic(false);
                        tailFuncp->isLoose(true);
                        tailFuncp->isConst(false);
                        tailFuncp->declPrivate(true);
                        batch[k]->m_scopep->addBlocksp(tailFuncp);
                        for (AstNode* const tsp : ei.m_tailStmts) {
                            tsp->unlinkFrBack();
                            tailFuncp->addStmtsp(tsp);
                        }

                        std::vector<AstVarScope*> tailSnaps;
                        for (AstVarScope* const tv : ei.m_tailWrites) {
                            tailSnaps.push_back(allocSnapLike(tv));
                        }
                        AstNode* tailSavep = nullptr;
                        AstNodeExpr* tailSamep
                            = buildSaveAndSame(flp, ei.m_tailWrites, tailSnaps, tailSavep);

                        AstVarScope* const preSameBitp = scopeTopp->createTemp(
                            "__Vclkskip_ep_ps" + cvtToStr(snapSeqId++), 1);
                        preSameBitp->trace(false);
                        preSameBitp->varp()->trace(false);
                        addList(laneStmts,
                                new AstAssign{flp, new AstVarRef{flp, preSameBitp, VAccess::WRITE},
                                              preSamep});

                        AstNodeExpr* const needTailCond = new AstLogOr{
                            flp, new AstLogNot{flp, testMaskBit(flp, extSettledp, k)},
                            new AstLogNot{flp, new AstVarRef{flp, preSameBitp, VAccess::READ}}};

                        AstNode* tailRunBodyp = tailSavep;
                        AstCCall* const tCallp = new AstCCall{flp, tailFuncp};
                        tCallp->dtypeSetVoid();
                        addList(tailRunBodyp, tCallp->makeStmt());
                        addList(tailRunBodyp,
                                new AstAssign{
                                    flp, new AstVarRef{flp, extSettledp, VAccess::WRITE},
                                    new AstOr{flp, new AstVarRef{flp, extSettledp, VAccess::READ},
                                              epochU64Const(flp, bitK)}});
                        AstNodeExpr* const dirtyCond = new AstLogOr{
                            flp,
                            new AstLogNot{flp, new AstVarRef{flp, preSameBitp, VAccess::READ}},
                            new AstLogNot{flp, tailSamep}};
                        AstNode* dirtyStmts = new AstAssign{
                            flp, new AstVarRef{flp, seqSettledp, VAccess::WRITE},
                            new AstAnd{flp, new AstVarRef{flp, seqSettledp, VAccess::READ},
                                       epochU64Const(flp, ~bitK)}};
                        addList(dirtyStmts,
                                new AstAssign{
                                    flp, new AstVarRef{flp, combSettledp, VAccess::WRITE},
                                    new AstAnd{flp,
                                               new AstVarRef{flp, combSettledp, VAccess::READ},
                                               epochU64Const(flp, ~bitK)}});
                        addList(tailRunBodyp, new AstIf{flp, dirtyCond, dirtyStmts});

                        AstIf* const tailIfp = new AstIf{flp, needTailCond, tailRunBodyp};
                        tailIfp->branchPred(VBranchPred::BP_UNLIKELY);
                        addList(laneStmts, tailIfp);
                        ++statGuardedCalls;
                    } else {
                        AstNode* dirtyStmts = new AstAssign{
                            flp, new AstVarRef{flp, seqSettledp, VAccess::WRITE},
                            new AstAnd{flp, new AstVarRef{flp, seqSettledp, VAccess::READ},
                                       epochU64Const(flp, ~bitK)}};
                        addList(dirtyStmts,
                                new AstAssign{
                                    flp, new AstVarRef{flp, combSettledp, VAccess::WRITE},
                                    new AstAnd{flp,
                                               new AstVarRef{flp, combSettledp, VAccess::READ},
                                               epochU64Const(flp, ~bitK)}});
                        AstIf* const chgIfp
                            = new AstIf{flp, new AstLogNot{flp, preSamep}, dirtyStmts};
                        chgIfp->branchPred(VBranchPred::BP_UNLIKELY);
                        addList(laneStmts, chgIfp);
                    }
                    addList(blockReplp, laneStmts);
                }
                (void)maxPre;
                (void)maxTail;
                (void)placeholderp;
                // Replace the temporary comment marker with blockReplp.
                AstNode* markerp = nullptr;
                for (AstNode* sp = sites[batch[0]->m_extSites[e].m_siteIdx].m_ifp->thensp(); sp;
                     sp = sp->nextp()) {
                    if (AstComment* const cmp = VN_CAST(sp, Comment)) {
                        if (cmp->name() == "clkskip-epoch-ext") {
                            markerp = cmp;
                            break;
                        }
                    }
                }
                UASSERT(markerp && blockReplp, "missing ext replacement marker");
                markerp->replaceWith(blockReplp);
                VL_DO_DANGLING(markerp->deleteTree(), markerp);
            }

            // 4d. Pure _nba_comb block -> out-of-line helper so settled path is 3 instructions.
            {
                FileLine* const flp = sites[batch[0]->m_combSites.front()].m_stmtp->fileline();
                AstCFunc* const combHelperp = new AstCFunc{
                    flp, "_clkskip_epoch_comb__" + cvtToStr(helperSeqId++), scopeTopp, ""};
                combHelperp->dontCombine(true);
                combHelperp->isStatic(false);
                combHelperp->isLoose(true);
                combHelperp->isConst(false);
                combHelperp->declPrivate(true);
                scopeTopp->addBlocksp(combHelperp);

                AstNode* anchorStmtp = sites[batch[0]->m_combSites.front()].m_stmtp;
                AstNode* inlineFastp = new AstAssign{
                    flp, new AstVarRef{flp, combRunp, VAccess::WRITE},
                    new AstAnd{flp,
                               new AstNot{flp, new AstVarRef{flp, combSettledp, VAccess::READ}},
                               epochU64Const(flp, allOnes)}};
                AstCCall* const hCallp = new AstCCall{flp, combHelperp};
                hCallp->dtypeSetVoid();
                AstIf* const fastIfp = new AstIf{
                    flp,
                    new AstNeq{flp, new AstVarRef{flp, combRunp, VAccess::READ},
                               epochU64Const(flp, 0ULL)},
                    hCallp->makeStmt()};
                fastIfp->branchPred(VBranchPred::BP_UNLIKELY);
                addList(inlineFastp, fastIfp);
                anchorStmtp->replaceWith(inlineFastp);

                for (size_t k = 0; k < N; ++k) {
                    AstNode* savep = nullptr;
                    AstNodeExpr* const samep
                        = buildSaveAndSame(flp, batch[k]->m_combWrites, combSnaps, savep);
                    AstNode* laneBodyp = savep;
                    for (size_t c = 0; c < batch[k]->m_combSites.size(); ++c) {
                        AstStmtExpr* const cs = sites[batch[k]->m_combSites[c]].m_stmtp;
                        if (!(k == 0 && c == 0)) cs->unlinkFrBack();
                        addList(laneBodyp, cs);
                    }
                    const uint64_t bitK = uint64_t{1} << k;
                    AstIf* const settleIfp = new AstIf{
                        flp, samep,
                        new AstAssign{
                            flp, new AstVarRef{flp, combSettledp, VAccess::WRITE},
                            new AstOr{flp, new AstVarRef{flp, combSettledp, VAccess::READ},
                                      epochU64Const(flp, bitK)}},
                        new AstAssign{
                            flp, new AstVarRef{flp, seqSettledp, VAccess::WRITE},
                            new AstAnd{flp, new AstVarRef{flp, seqSettledp, VAccess::READ},
                                       epochU64Const(flp, ~bitK)}}};
                    addList(laneBodyp, settleIfp);
                    if (N == 1) {
                        combHelperp->addStmtsp(laneBodyp);
                    } else {
                        combHelperp->addStmtsp(
                            new AstIf{flp, testMaskBit(flp, combRunp, k), laneBodyp});
                    }
                    statGuardedCalls += batch[k]->m_combSites.size();
                }
            }

            statGroups += 2 + m0->m_trailingSeqSites.size() + m0->m_extSites.size();
            statScopes += N;
        }
    }

    // ----------------------------------------------------------------------
    // 5. Emit cold invalidation resets at the tail of every cold writer
    // ----------------------------------------------------------------------
    size_t statColdInv = 0;
    for (const auto& kv : coldResets) {
        AstCFunc* const cfp = kv.first;
        FileLine* const flp = cfp->fileline();
        for (AstVarScope* const maskVscp : kv.second) {
            cfp->addStmtsp(new AstAssign{flp, new AstVarRef{flp, maskVscp, VAccess::WRITE},
                                         epochU64Const(flp, 0ULL)});
            ++statColdInv;
        }
    }

    V3Stats::addStat("Optimizations, Clock skip epoch groups", statGroups);
    V3Stats::addStat("Optimizations, Clock skip epoch scopes", statScopes);
    V3Stats::addStat("Optimizations, Clock skip epoch guarded calls", statGuardedCalls);
    V3Stats::addStat("Optimizations, Clock skip epoch cold invalidators", statColdInv);
    V3Global::dumpCheckGlobalTree("clkskipepoch", 0, dumpTree() >= 3);
}
