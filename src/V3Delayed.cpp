// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
// DESCRIPTION: Verilator: Add temporaries, such as for delayed nodes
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
// Modified by: Etienne Cimon, 2026 - footprint-aware BLKANDNBLK; route
//              compatible packed delayed writes through the flagged
//              per-select commit so mixed writes are actually safe.
//
//*************************************************************************
// V3Delayed's Transformations:
//
// Each module:
//      Replace ASSIGNDLY var, exp
//          With   ASSIGNDLY newvar, exp
//          At top of block:  VAR  newvar
//          At bottom of block: ASSIGNW var newvar
//              Need _x_dly = x at top of active if "x" is not always set
//                      For now we'll say it's set if at top of block (not under IF, etc)
//              Need x = _x_dly at bottom of active if "x" is never referenced on LHS
//                      in the active, and above rule applies too.
//                      (If so, use x on LHS, not _x_dly.)
//
//      If a signal is set in multiple always blocks, we need a dly read & set with
//      multiple clock sensitivities.  We have 3 options:
//          1. When detected, make a new ACTIVE and move earlier created delayed assignment there
//          2. Form unique ACTIVE for every multiple clocked assignment
//          3. Predetect signals from multiple always blocks and do #2 on them
//          Since all 3 require a top activation cleanup, we do #2 which is easiest.
//
// ASSIGNDLY (BITSEL(ARRAYSEL (VARREF(v), bits), selbits), rhs)
// ->   VAR __Vdlyvset_x
//      VAR __Vdlyvval_x
//      VAR __Vdlyvdim_x
//      VAR __Vdlyvlsb_x
//      ASSIGNW (__Vdlyvset_x,0)
//      ...
//      ASSIGNW (VARREF(__Vdlyvval_x), rhs)
//      ASSIGNW (__Vdlyvdim_x, dimension_number)
//      ASSIGNW (__Vdlyvset_x, 1)
//      ...
//      ASSIGNW (BITSEL(ARRAYSEL(VARREF(x), __Vdlyvdim_x), __Vdlyvlsb_x), __Vdlyvval_x)
//
//*************************************************************************

#include "config_build.h"
#include "verilatedos.h"

#include "V3Delayed.h"

#include "V3Ast.h"
#include "V3Global.h"
#include "V3Stats.h"

#include <algorithm>
#include <deque>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

VL_DEFINE_DEBUG_FUNCTIONS;

//######################################################################
// Delayed state, as a visitor of each AstNode

class DelayedVisitor final : public VNVisitor {
private:
    // NODE STATE
    // Cleared each module:
    //  AstVarScope::user1p()   -> AstVarScope*.  Points to temp var created.
    //  AstVarScope::user2p()   -> AstActive*.  Points to activity block of signal
    //                                       (valid when AstVarScope::user1p is valid)
    //  AstVarScope::user3p()   -> AstAlwaysPost*.  Post block for this variable used for
    //                                              AssignDlys in suspendable processes
    //  AstVarScope::user4p()   -> AstAlwaysPost*.  Post block for this variable
    //  AstVar::user2()         -> bool.  Set true if already made warning
    //  AstVarRef::user2()      -> bool.  Set true if already processed
    //  AstAlwaysPost::user2()  -> ActActive*.  Points to activity block of signal
    //                                      (valid when AstAlwaysPost::user4p is valid)
    //  AstAlwaysPost::user4()  -> AstIf*.  Last IF (__Vdlyvset__) created under this AlwaysPost
    // Cleared each scope/active:
    //  AstAssignDly::user3()   -> AstVarScope*.  __Vdlyvset__ created for this assign
    //  AstAlwaysPost::user3()  -> AstVarScope*.  __Vdlyvset__ last referenced in IF
    const VNUser1InUse m_inuser1;
    const VNUser2InUse m_inuser2;
    const VNUser3InUse m_inuser3;
    const VNUser4InUse m_inuser4;

    // STATE
    AstActive* m_activep = nullptr;  // Current activate
    const AstCFunc* m_cfuncp = nullptr;  // Current public C Function
    AstAssignDly* m_nextDlyp = nullptr;  // Next delayed assignment in a list of assignments
    AstNodeProcedure* m_procp = nullptr;  // Current process
    std::set<AstSenTree*> m_timingDomains;  // Timing resume domains
    bool m_inDly = false;  // True in delayed assignments
    bool m_inLoop = false;  // True in for loops
    bool m_inInitial = false;  // True in static initializers and initial blocks
    bool m_inSuspendableOrFork = false;  // True in suspendable processes and forks
    bool m_ignoreBlkAndNBlk = false;  // Suppress delayed assignment BLKANDNBLK
    using VarMap = std::map<const std::pair<AstNodeModule*, std::string>, AstVar*>;
    VarMap m_modVarMap;  // Table of new var names created under module
    VDouble0 m_statSharedSet;  // Statistic tracking
    std::unordered_map<const AstVarScope*, int> m_scopeVecMap;  // Next var number for each scope

    // METHODS

    const AstNode* containingAssignment(const AstNode* nodep) {
        while (nodep && !VN_IS(nodep, NodeAssign)) nodep = nodep->backp();
        return nodep;
    }

    // Write footprint of one blocking or delayed assignment, used by the
    // BLKANDNBLK overlap analysis. KIND::BITS is a constant packed bit
    // range [lo,hi); KIND::ELEMS a constant unpacked index tuple; KIND::WHOLE
    // anything that cannot be proven disjoint (plain variable, non-constant
    // select, mixed select kinds, ...).
    struct MixedWrite final {
        enum Kind : uint8_t { WHOLE, BITS, ELEMS } kind = WHOLE;
        uint64_t lo = 0;
        uint64_t hi = 0;
        std::vector<uint64_t> elems;
        bool isNba = false;
        // True when the delayed write's commit only touches the written
        // footprint: writes lowered through createDlyOnSet commit the exact
        // select under a flag, and whole-variable shadow commits are safe
        // because the NBA value wins on every bit. False for partial writes
        // on the full-shadow scheme, whose post-commit copies the entire
        // variable and could clobber unrelated blocking writes.
        bool preciseCommit = true;
        // True when the write sits in a clocked (or suspendable) process.
        // Clocked blocking writes are ordered before the delayed-assignment
        // commit, so mixed pairs involving them are safe even on overlapping
        // footprints. Only combinational blocking writes can race the commit.
        bool inClocked = false;
        // FileLines outlive the AST nodes that referenced them (they are only
        // released by FileLine::deleteAllRemaining at the end of the compile),
        // so they stay valid after the write node itself is rewritten away.
        const FileLine* refFl = nullptr;    // write reference location
        const FileLine* assignFl = nullptr; // containing assignment location
    };
    std::map<AstVarScope*, std::vector<MixedWrite>> m_mixedWrites;
    std::unordered_set<AstVarScope*> m_warnedMixedWrites;
    // Variables whose delayed writes are lowered through createDlyOnSet
    // (flagged per-select commits) vs the full-shadow AstVarRef path. Once a
    // variable uses one scheme, later delayed writes to it must stay
    // consistent or the two commit mechanisms would interleave incorrectly.
    std::unordered_set<AstVarScope*> m_dlyOnSetVars;
    std::unordered_set<AstVarScope*> m_simpleDlyVars;

    // Compute the write footprint of a write VarRef by walking the select
    // chain above it (Sel bit-ranges and ArraySel element indices with
    // constant operands only).
    MixedWrite footprintOf(AstNodeVarRef* nodep) {
        MixedWrite fp;
        fp.refFl = nodep->fileline();
        if (const AstNode* const assignp = containingAssignment(nodep)) {
            fp.assignFl = assignp->fileline();
        }
        if (!fp.assignFl) fp.assignFl = fp.refFl;
        AstNode* curp = nodep;
        bool sawSel = false;
        bool sawArr = false;
        int64_t bitLo = 0;
        uint64_t bitW = 0;
        while (true) {
            AstNode* const parentp = curp->backp();
            if (AstSel* const selp = VN_CAST(parentp, Sel)) {
                if (selp->fromp() != curp || sawArr) {
                    fp.kind = MixedWrite::WHOLE;
                    return fp;
                }
                AstConst* const lsb = VN_CAST(selp->lsbp(), Const);
                AstConst* const wid = VN_CAST(selp->widthp(), Const);
                if (!lsb || !wid) {
                    fp.kind = MixedWrite::WHOLE;
                    return fp;
                }
                bitLo += lsb->toSInt();
                bitW = wid->toUInt();
                sawSel = true;
                curp = selp;
            } else if (AstArraySel* const arrp = VN_CAST(parentp, ArraySel)) {
                if (arrp->fromp() != curp || sawSel) {
                    fp.kind = MixedWrite::WHOLE;
                    return fp;
                }
                AstConst* const idx = VN_CAST(arrp->bitp(), Const);
                if (!idx) {
                    fp.kind = MixedWrite::WHOLE;
                    return fp;
                }
                fp.elems.push_back(idx->toUInt());
                sawArr = true;
                curp = arrp;
            } else {
                break;
            }
        }
        if (bitLo < 0) {
            fp.kind = MixedWrite::WHOLE;
            return fp;
        }
        if (sawSel) {
            fp.kind = MixedWrite::BITS;
            fp.lo = static_cast<uint64_t>(bitLo);
            fp.hi = fp.lo + bitW;
        } else if (sawArr) {
            fp.kind = MixedWrite::ELEMS;
        }
        return fp;
    }

    static bool footprintsOverlap(const MixedWrite& a, const MixedWrite& b) {
        if (a.kind == MixedWrite::WHOLE || b.kind == MixedWrite::WHOLE) return true;
        if (a.kind == MixedWrite::BITS && b.kind == MixedWrite::BITS) {
            return a.lo < b.hi && b.lo < a.hi;
        }
        if (a.kind == MixedWrite::ELEMS && b.kind == MixedWrite::ELEMS) {
            // Overlap unless a differing index proves disjoint elements; a
            // strict prefix means one side selects a containing sub-array.
            const size_t n = std::min(a.elems.size(), b.elems.size());
            for (size_t i = 0; i < n; ++i) {
                if (a.elems[i] != b.elems[i]) return false;
            }
            return true;
        }
        return true;  // kind mismatch: cannot prove disjoint
    }

    void warnMixedWrites(AstVarScope* vscp, const MixedWrite& blk,
                         const MixedWrite& dly) {
        const FileLine* const blockingp = blk.assignFl ? blk.assignFl : blk.refFl;
        const FileLine* const nonblockingp = dly.assignFl ? dly.assignFl : dly.refFl;
        vscp->v3warn(
            BLKANDNBLK,
            "Unsupported: Blocked and non-blocking assignments to same variable: "
                << vscp->varp()->prettyNameQ() << '\n'
                << vscp->warnContextPrimary() << '\n'
                << blockingp->warnOther() << "... Location of blocking assignment\n"
                << blockingp->warnContextSecondary() << '\n'
                << nonblockingp->warnOther() << "... Location of nonblocking assignment\n"
                << nonblockingp->warnContextSecondary());
    }

    void markVarUsage(AstNodeVarRef* nodep, bool isNba, bool preciseDlyCommit = true) {
        // Ignore if warning is disabled on this reference (used by V3Force).
        if (nodep->fileline()->warnIsOff(V3ErrorCode::BLKANDNBLK)) return;
        if (m_ignoreBlkAndNBlk) return;
        MixedWrite fp = footprintOf(nodep);
        fp.isNba = isNba;
        fp.preciseCommit = preciseDlyCommit;
        if (isNba && !preciseDlyCommit) {
            // Full-shadow partial commit: cannot prove which bits the post
            // commit will touch, so treat the footprint as the whole variable.
            fp.kind = MixedWrite::WHOLE;
        }
        fp.inClocked = m_activep && m_activep->hasClocked();
        std::vector<MixedWrite>& writes = m_mixedWrites[nodep->varScopep()];
        // Warn once per variable on the first unsafe blocking/non-blocking
        // pair. Following the upstream BLKANDNBLK semantics, a pair is unsafe
        // only when the footprints overlap AND the blocking side is in
        // combinational logic: there the NBA post-commit can race the
        // combinational re-evaluation on the same bits. Disjoint footprints
        // are supported (the commit preserves untouched bits through the
        // shadow), and blocking writes in clocked/suspendable logic are
        // ordered before the commit, so they are safe even when overlapping.
        if (m_warnedMixedWrites.count(nodep->varScopep())) {
            writes.push_back(std::move(fp));
            return;
        }
        for (const MixedWrite& prev : writes) {
            if (prev.isNba == isNba) continue;
            const MixedWrite& blk = isNba ? prev : fp;
            const MixedWrite& dly = isNba ? fp : prev;
            if (footprintsOverlap(prev, fp) && (!blk.inClocked || !dly.preciseCommit)) {
                warnMixedWrites(nodep->varScopep(), isNba ? prev : fp, isNba ? fp : prev);
                m_warnedMixedWrites.insert(nodep->varScopep());
                break;
            }
        }
        writes.push_back(std::move(fp));
    }
    AstVarScope* createVarSc(AstVarScope* oldvarscp, const string& name,
                             int width /*0==fromoldvar*/, AstNodeDType* newdtypep) {
        // Because we've already scoped it, we may need to add both the AstVar and the AstVarScope
        UASSERT_OBJ(oldvarscp->scopep(), oldvarscp, "Var unscoped");
        AstVar* varp;
        AstNodeModule* const addmodp = oldvarscp->scopep()->modp();
        // We need a new AstVar, but only one for all scopes, to match the new AstVarScope
        const auto it = m_modVarMap.find(std::make_pair(addmodp, name));
        if (it != m_modVarMap.end()) {
            // Created module's AstVar earlier under some other scope
            varp = it->second;
        } else {
            if (newdtypep) {
                varp = new AstVar{oldvarscp->fileline(), VVarType::BLOCKTEMP, name, newdtypep};
            } else if (width == 0) {
                varp = new AstVar{oldvarscp->fileline(), VVarType::BLOCKTEMP, name,
                                  oldvarscp->varp()};
                varp->dtypeFrom(oldvarscp);
            } else {  // Used for vset and dimensions, so can zero init
                varp = new AstVar{oldvarscp->fileline(), VVarType::BLOCKTEMP, name,
                                  VFlagBitPacked{}, width};
            }
            addmodp->addStmtsp(varp);
            m_modVarMap.emplace(std::make_pair(addmodp, name), varp);
        }

        AstVarScope* const varscp
            = new AstVarScope{oldvarscp->fileline(), oldvarscp->scopep(), varp};
        oldvarscp->scopep()->addVarsp(varscp);
        return varscp;
    }

    // ---- Per-element commit queue for array NBAs inside a rolled loop ----
    // `arr[idx] <= rhs` (or a part-select of the element) inside a loop that
    // V3Unroll kept rolled cannot use the single-slot __Vdlyvdim/__Vdlyvval
    // temporaries (they record one index). Each such loop gets, per array, a
    // queue of (index, mask, value) entries sized trips x statements; the
    // body pushes, the NBA region drains in push order:
    //     arr[dim[k]] = (arr[dim[k]] & ~msk[k]) | val[k]
    // A queue is closed when its loop ends, so a later NBA to the same array
    // (single-slot or another loop) is committed after it, in program order.
    // This replaces the O(table) shadow copy per edge of the first version.
    struct ArrayQueue final {
        AstVarScope* cntp = nullptr;
        AstVarScope* dimp = nullptr;
        AstVarScope* mskp = nullptr;
        AstVarScope* valp = nullptr;
        AstVarScope* kp = nullptr;
        AstUnpackArrayDType* dimDtp = nullptr;
        AstUnpackArrayDType* mskDtp = nullptr;
        AstUnpackArrayDType* valDtp = nullptr;
        int depth = 0;  // entries needed: sum over queued statements of their trip products
        int loopLevel = 0;  // the loop that opened it
    };
    std::unordered_map<const AstVarScope*, ArrayQueue> m_arrayQueues;  // open queues
    int m_loopLevel = 0;  // nesting depth of AstWhile
    int m_loopTrips = 1;  // product of known trip counts of the enclosing loops (0 = unknown)
    VDouble0 m_statArrayQueues;
    VDouble0 m_statArrayQueueStmts;

    static AstUnpackArrayDType* newQueueDType(FileLine* fl, AstNodeDType* elemDtp) {
        AstUnpackArrayDType* const dtp
            = new AstUnpackArrayDType{fl, elemDtp, new AstRange{fl, 0, 0}};
        v3Global.rootp()->typeTablep()->addTypesp(dtp);
        return dtp;
    }
    static void resizeQueueDType(AstUnpackArrayDType* dtp, int depth) {
        AstRange* const oldp = dtp->rangep();
        AstRange* const newp = new AstRange{dtp->fileline(), depth - 1, 0};
        oldp->replaceWith(newp);
        VL_DO_DANGLING(oldp->deleteTree(), oldp);
        // (an unpacked array's width() is its element width; only the range moves)
    }
    // Close the queues opened at this loop level: their depth is final.
    void closeQueues(int level) {
        for (auto it = m_arrayQueues.begin(); it != m_arrayQueues.end();) {
            if (it->second.loopLevel == level) {
                ArrayQueue& q = it->second;
                const int depth = q.depth < 1 ? 1 : q.depth;
                resizeQueueDType(q.dimDtp, depth);
                resizeQueueDType(q.mskDtp, depth);
                resizeQueueDType(q.valDtp, depth);
                it = m_arrayQueues.erase(it);
            } else {
                ++it;
            }
        }
    }
    static AstNodeExpr* qref(FileLine* fl, AstVarScope* vscp, VAccess access) {
        return new AstVarRef{fl, vscp, access};
    }
    static AstNodeExpr* qelem(FileLine* fl, AstVarScope* arrp, AstVarScope* idxp,
                              VAccess access) {
        return new AstArraySel{fl, qref(fl, arrp, access), qref(fl, idxp, VAccess::READ)};
    }
    bool rewriteLoopQueue(AstAssignDly* nodep) {
        if (!m_procp || !m_activep || m_loopTrips <= 0) return false;
        AstNodeExpr* const lhsp = nodep->lhsp();
        AstSel* const selp = VN_CAST(lhsp, Sel);
        AstArraySel* const arrselp = VN_CAST(selp ? selp->fromp() : lhsp, ArraySel);
        if (!arrselp) return false;
        AstVarRef* const varrefp = VN_CAST(arrselp->fromp(), VarRef);
        if (!varrefp || !varrefp->varScopep()) return false;  // multi-dimensional: old path
        AstVarScope* const oldvscp = varrefp->varScopep();
        const AstUnpackArrayDType* const adtypep
            = VN_CAST(oldvscp->dtypep()->skipRefp(), UnpackArrayDType);
        if (!adtypep) return false;
        AstNodeDType* const elemDtp = adtypep->subDTypep()->skipRefp();
        if (VN_IS(elemDtp, UnpackArrayDType) || !elemDtp->isIntegralOrPacked()) return false;
        if (elemDtp->isDouble() || elemDtp->isString()) return false;
        const int ew = elemDtp->width();
        if (selp && !VN_IS(selp->widthp(), Const)) return false;
        if (selp && (selp->width() > ew)) return false;

        FileLine* const fl = nodep->fileline();
        ArrayQueue& q = m_arrayQueues[oldvscp];
        if (!q.cntp) {
            const int num = m_scopeVecMap[oldvscp]++;
            const string base = oldvscp->varp()->shortName() + "__q" + cvtToStr(num);
            AstNodeDType* const idxDtp = arrselp->bitp()->dtypep();
            q.dimDtp = newQueueDType(fl, idxDtp);
            q.mskDtp = newQueueDType(fl, elemDtp);
            q.valDtp = newQueueDType(fl, elemDtp);
            q.cntp = createVarSc(oldvscp, "__Vdlyqn__" + base, 32, nullptr);
            q.kp = createVarSc(oldvscp, "__Vdlyqk__" + base, 32, nullptr);
            q.dimp = createVarSc(oldvscp, "__Vdlyqd__" + base, 0, q.dimDtp);
            q.mskp = createVarSc(oldvscp, "__Vdlyqm__" + base, 0, q.mskDtp);
            q.valp = createVarSc(oldvscp, "__Vdlyqv__" + base, 0, q.valDtp);
            q.loopLevel = m_loopLevel;
            // count reset at the start of the active, drain in the array's post block
            AstActive* const actp = createActive(varrefp);
            actp->addStmtsp(new AstAssignPre{fl, qref(fl, q.cntp, VAccess::WRITE),
                                             new AstConst{fl, 0}});
            AstAlwaysPost* finalp = VN_AS(oldvscp->user4p(), AlwaysPost);
            if (!finalp) {
                finalp = new AstAlwaysPost{fl, nullptr /*sens*/, nullptr /*body*/};
                AstActive* const newactp = createActive(varrefp);
                newactp->addStmtsp(finalp);
                oldvscp->user4p(finalp);
                finalp->user2p(newactp);
            } else {
                checkActivePost(varrefp, VN_AS(finalp->user2p(), Active));
            }
            // k = 0; while (k < n) { arr[d[k]] = (arr[d[k]] & ~m[k]) | v[k]; k = k + 1; }
            AstAssign* const kinitp
                = new AstAssign{fl, qref(fl, q.kp, VAccess::WRITE), new AstConst{fl, 0}};
            AstNodeExpr* const condp = new AstLt{fl, qref(fl, q.kp, VAccess::READ),
                                                 qref(fl, q.cntp, VAccess::READ)};
            AstVarRef* const arrWp = new AstVarRef{fl, oldvscp, VAccess::WRITE};
            arrWp->user2(true);  // the drain's blocking write is the NBA commit itself
            AstNodeExpr* const oldValp = new AstArraySel{
                fl, new AstVarRef{fl, oldvscp, VAccess::READ}, qelem(fl, q.dimp, q.kp, VAccess::READ)};
            AstNodeExpr* const keptp = new AstAnd{
                fl, oldValp, new AstNot{fl, qelem(fl, q.mskp, q.kp, VAccess::READ)}};
            AstNodeExpr* const newValp
                = new AstOr{fl, keptp, qelem(fl, q.valp, q.kp, VAccess::READ)};
            AstAssign* const bodyp = new AstAssign{
                fl, new AstArraySel{fl, arrWp, qelem(fl, q.dimp, q.kp, VAccess::READ)}, newValp};
            AstAssign* const incp = new AstAssign{
                fl, qref(fl, q.kp, VAccess::WRITE),
                new AstAdd{fl, qref(fl, q.kp, VAccess::READ), new AstConst{fl, 1}}};
            AstWhile* const drainp = new AstWhile{fl, condp, bodyp, incp};
            finalp->addStmtsp(kinitp);
            finalp->addStmtsp(drainp);
            // a later single-slot NBA to this array must not share an IF chain across the drain
            finalp->user3p(nullptr);
            finalp->user4p(nullptr);
            ++m_statArrayQueues;
            UINFO(4, "  NBA queue " << oldvscp << " trips=" << m_loopTrips << endl);
        }
        q.depth += m_loopTrips;
        ++m_statArrayQueueStmts;

        // push: d[n] = idx; m[n] = mask; v[n] = value << lsb; n = n + 1
        AstNodeExpr* const idxp = arrselp->bitp()->unlinkFrBack();
        AstNodeExpr* const rhsp = nodep->rhsp()->unlinkFrBack();
        AstNodeExpr* maskp = nullptr;
        AstNodeExpr* valp = nullptr;
        if (!selp) {
            V3Number ones{nodep, ew};
            ones.setAllBits1();
            maskp = new AstConst{fl, ones};
            if (rhsp->width() == ew) {
                valp = rhsp;
            } else {
                valp = new AstExtend{fl, rhsp};
                valp->dtypeFrom(elemDtp);
            }
        } else {
            const int sw = selp->widthConst();
            AstNodeExpr* const lsbp = selp->lsbp()->unlinkFrBack();
            V3Number lowOnes{nodep, ew};
            lowOnes.setMask(sw);
            AstNodeExpr* extp = rhsp;
            if (rhsp->width() != ew) {
                extp = new AstExtend{fl, rhsp};
                extp->dtypeFrom(elemDtp);
            }
            if (VN_IS(lsbp, Const)) {
                const int lsb = VN_AS(lsbp, Const)->toSInt();
                V3Number m{nodep, ew};
                m.opShiftL(lowOnes, V3Number{nodep, 32, static_cast<uint32_t>(lsb)});
                maskp = new AstConst{fl, m};
                AstNodeExpr* const shp
                    = new AstShiftL{fl, extp, new AstConst{fl, static_cast<uint32_t>(lsb)}};
                shp->dtypeFrom(elemDtp);
                valp = shp;
                VL_DO_DANGLING(lsbp->deleteTree(), lsbp);
            } else {
                AstNodeExpr* const mshp = new AstShiftL{fl, new AstConst{fl, lowOnes}, lsbp};
                mshp->dtypeFrom(elemDtp);
                maskp = mshp;
                AstNodeExpr* const shp = new AstShiftL{fl, extp, lsbp->cloneTree(false)};
                shp->dtypeFrom(elemDtp);
                valp = shp;
            }
        }
        AstNode* const listp = new AstAssign{fl, qelem(fl, q.dimp, q.cntp, VAccess::WRITE), idxp};
        listp->addNext(new AstAssign{fl, qelem(fl, q.mskp, q.cntp, VAccess::WRITE), maskp});
        listp->addNext(new AstAssign{fl, qelem(fl, q.valp, q.cntp, VAccess::WRITE), valp});
        listp->addNext(new AstAssign{
            fl, qref(fl, q.cntp, VAccess::WRITE),
            new AstAdd{fl, qref(fl, q.cntp, VAccess::READ), new AstConst{fl, 1}}});
        nodep->replaceWith(listp);
        VL_DO_DANGLING(nodep->deleteTree(), nodep);
        return true;
    }
    AstActive* createActive(AstNode* varrefp) {
        AstActive* const newactp
            = new AstActive{varrefp->fileline(), "sequentdly", m_activep->sensesp()};
        // Was addNext(), but addNextHere() avoids a linear search.
        m_activep->addNextHere(newactp);
        return newactp;
    }
    void checkActivePost(AstVarRef* varrefp, AstActive* oldactivep) {
        // Check for MULTIDRIVEN, and if so make new sentree that joins old & new sentree
        UASSERT_OBJ(oldactivep, varrefp, "<= old dly assignment not put under sensitivity block");
        if (oldactivep->sensesp() != m_activep->sensesp()) {
            if (!varrefp->varp()->fileline()->warnIsOff(V3ErrorCode::MULTIDRIVEN)
                && !varrefp->varp()->user2()) {
                varrefp->varp()->v3warn(
                    MULTIDRIVEN,
                    "Signal has multiple driving blocks with different clocking: "
                        << varrefp->varp()->prettyNameQ() << '\n'
                        << varrefp->warnOther() << "... Location of first driving block\n"
                        << varrefp->warnContextPrimary() << '\n'
                        << oldactivep->warnOther() << "... Location of other driving block\n"
                        << oldactivep->warnContextSecondary());
                varrefp->varp()->user2(true);
            }
            UINFO(4, "AssignDupDlyVar: " << varrefp << endl);
            UINFO(4, "  Act: " << m_activep << endl);
            UINFO(4, "  Act: " << oldactivep << endl);
            // Make a new sensitivity list, which is the combination of both blocks
            AstSenItem* const sena = m_activep->sensesp()->sensesp()->cloneTree(true);
            AstSenItem* const senb = oldactivep->sensesp()->sensesp()->cloneTree(true);
            AstSenTree* const treep = new AstSenTree{m_activep->fileline(), sena};
            if (senb) treep->addSensesp(senb);
            if (AstSenTree* const storep = oldactivep->sensesStorep()) {
                storep->unlinkFrBack();
                pushDeletep(storep);
            }
            oldactivep->sensesStorep(treep);
            oldactivep->sensesp(treep);
        }
    }

    AstNodeExpr* createDlyOnSet(AstAssignDly* nodep, AstNodeExpr* lhsp) {
        // Create delayed assignment
        // See top of this file for transformation
        // Return the new LHS for the assignment, Null = unlink
        // Find selects
        AstNodeExpr* newlhsp = nullptr;  // nullptr = unlink old assign
        const AstSel* bitselp = nullptr;
        AstArraySel* arrayselp = nullptr;
        AstVarRef* varrefp = nullptr;
        if (VN_IS(lhsp, Sel)) {
            bitselp = VN_AS(lhsp, Sel);
            arrayselp = VN_CAST(bitselp->fromp(), ArraySel);
            if (!arrayselp) varrefp = VN_AS(bitselp->fromp(), VarRef);
        } else if (VN_IS(lhsp, ArraySel)) {
            arrayselp = VN_AS(lhsp, ArraySel);
        } else {
            varrefp = VN_AS(lhsp, VarRef);
        }
        if (arrayselp) {
            UASSERT_OBJ(!VN_IS(arrayselp->dtypep()->skipRefp(), UnpackArrayDType), nodep,
                        "ArraySel with unpacked arrays should have been removed in V3Slice");
            UINFO(4, "AssignDlyArray: " << nodep << endl);
        } else {
            UASSERT_OBJ(varrefp, nodep, "No arraysel nor varref");
            UINFO(4, "AssignDlyOnSet: " << nodep << endl);
        }
        //=== Dimensions: __Vdlyvdim__
        std::deque<AstNodeExpr*> dimvalp;  // Assignment value for each dimension of assignment
        AstNode* dimselp = arrayselp;
        for (; VN_IS(dimselp, ArraySel); dimselp = VN_AS(dimselp, ArraySel)->fromp()) {
            AstNodeExpr* const valp = VN_AS(dimselp, ArraySel)->bitp()->unlinkFrBack();
            dimvalp.push_front(valp);
        }
        if (dimselp) varrefp = VN_AS(dimselp, VarRef);
        UASSERT_OBJ(varrefp, nodep, "No var underneath arraysels");
        UASSERT_OBJ(varrefp->varScopep(), varrefp, "Var didn't get varscoped in V3Scope.cpp");
        // Record the write for the BLKANDNBLK analysis while the select chain
        // is still intact. Skip unpacked arrays: their flagged commits are
        // precise, and historically they were exempt from this warning.
        if (!VN_IS(varrefp->varScopep()->dtypep()->skipRefp(), UnpackArrayDType)) {
            markVarUsage(varrefp, true, true);
        }
        varrefp->unlinkFrBack();
        const AstVar* const oldvarp = varrefp->varp();
        const int modVecNum = m_scopeVecMap[varrefp->varScopep()]++;
        //
        std::deque<AstNodeExpr*> dimreadps;  // Read value for each dimension of assignment
        for (unsigned dimension = 0; dimension < dimvalp.size(); dimension++) {
            AstNodeExpr* const dimp = dimvalp[dimension];
            if (VN_IS(dimp, Const)) {  // bit = const, can just use it
                dimreadps.push_front(dimp);
            } else {
                const string bitvarname = (string("__Vdlyvdim") + cvtToStr(dimension) + "__"
                                           + oldvarp->shortName() + "__v" + cvtToStr(modVecNum));
                AstVarScope* const bitvscp
                    = createVarSc(varrefp->varScopep(), bitvarname, dimp->width(), nullptr);
                AstAssign* const bitassignp = new AstAssign{
                    nodep->fileline(), new AstVarRef{nodep->fileline(), bitvscp, VAccess::WRITE},
                    dimp};
                nodep->addNextHere(bitassignp);
                dimreadps.push_front(new AstVarRef{nodep->fileline(), bitvscp, VAccess::READ});
            }
        }
        //
        //=== Bitselect: __Vdlyvlsb__
        AstNodeExpr* bitreadp = nullptr;  // Code to read Vdlyvlsb
        if (bitselp) {
            AstNodeExpr* const lsbvaluep = bitselp->lsbp()->unlinkFrBack();
            if (VN_IS(bitselp->fromp(), Const)) {
                // vlsb = constant, can just push constant into where we use it
                bitreadp = lsbvaluep;
            } else {
                const string bitvarname = (string("__Vdlyvlsb__") + oldvarp->shortName() + "__v"
                                           + cvtToStr(modVecNum));
                AstVarScope* const bitvscp
                    = createVarSc(varrefp->varScopep(), bitvarname, lsbvaluep->width(), nullptr);
                AstAssign* const bitassignp = new AstAssign{
                    nodep->fileline(), new AstVarRef{nodep->fileline(), bitvscp, VAccess::WRITE},
                    lsbvaluep};
                nodep->addNextHere(bitassignp);
                bitreadp = new AstVarRef{nodep->fileline(), bitvscp, VAccess::READ};
            }
        }
        //
        //=== Value: __Vdlyvval__
        AstNodeExpr* valreadp;  // Code to read Vdlyvval
        if (VN_IS(nodep->rhsp(), Const)) {
            // vval = constant, can just push constant into where we use it
            valreadp = nodep->rhsp()->unlinkFrBack();
        } else {
            const string valvarname
                = (string("__Vdlyvval__") + oldvarp->shortName() + "__v" + cvtToStr(modVecNum));
            AstVarScope* const valvscp
                = createVarSc(varrefp->varScopep(), valvarname, 0, nodep->rhsp()->dtypep());
            newlhsp = new AstVarRef{nodep->fileline(), valvscp, VAccess::WRITE};
            valreadp = new AstVarRef{nodep->fileline(), valvscp, VAccess::READ};
        }
        //
        //=== Setting/not setting boolean: __Vdlyvset__
        AstVarScope* setvscp;
        AstAssignPre* setinitp = nullptr;

        if (!m_inSuspendableOrFork && nodep->user3p()) {
            // Simplistic optimization.  If the previous statement in same scope was also a =>,
            // then we told this nodep->user3 we can use its Vdlyvset rather than making a new one.
            // This is good for code like:
            //    for (i=0; i<5; i++)  vector[i] <= something;
            setvscp = VN_AS(nodep->user3p(), VarScope);
            ++m_statSharedSet;
        } else {  // Create new one
            const string setvarname
                = (string("__Vdlyvset__") + oldvarp->shortName() + "__v" + cvtToStr(modVecNum));
            setvscp = createVarSc(varrefp->varScopep(), setvarname, 1, nullptr);
            if (!m_inSuspendableOrFork) {
                // Suspendables reset __Vdlyvset__ in the AstAlwaysPost
                setinitp = new AstAssignPre{
                    nodep->fileline(), new AstVarRef{nodep->fileline(), setvscp, VAccess::WRITE},
                    new AstConst{nodep->fileline(), 0}};
            }
            AstAssign* const setassignp = new AstAssign{
                nodep->fileline(), new AstVarRef{nodep->fileline(), setvscp, VAccess::WRITE},
                new AstConst{nodep->fileline(), AstConst::BitTrue{}}};
            nodep->addNextHere(setassignp);
        }
        if (m_nextDlyp) {  // Tell next assigndly it can share the variable
            m_nextDlyp->user3p(setvscp);
        }
        //
        // Create ALWAYSPOST for delayed variable
        // We add all logic to the same block if it's for the same memory
        // This ensures that multiple assignments to the same memory will result
        // in correctly ordered code - the last assignment must be last.
        // It also has the nice side effect of assisting cache locality.
        varrefp->user2Inc();  // Do not generate a warning for the blocking assignment
                              // that uses this varref
        AstNodeExpr* selectsp = varrefp;
        for (int dimension = int(dimreadps.size()) - 1; dimension >= 0; --dimension) {
            selectsp = new AstArraySel{nodep->fileline(), selectsp, dimreadps[dimension]};
        }
        if (bitselp) {
            selectsp = new AstSel{nodep->fileline(), selectsp, bitreadp,
                                  bitselp->widthp()->cloneTree(false)};
        }
        // Build "IF (changeit) ...
        UINFO(9, "   For " << setvscp << endl);
        UINFO(9, "     & " << varrefp << endl);
        AstAlwaysPost* finalp = nullptr;
        if (m_inSuspendableOrFork) {
            finalp = VN_AS(varrefp->varScopep()->user3p(), AlwaysPost);
            if (!finalp) {
                FileLine* const flp = nodep->fileline();
                finalp = new AstAlwaysPost{flp, nullptr, nullptr};
                UINFO(9, "     Created " << finalp << endl);
                if (!m_procp->user3p()) {
                    AstActive* const newactp = createActive(varrefp);
                    m_procp->user3p(newactp);
                    varrefp->varScopep()->user3p(finalp);
                }
                AstActive* const actp = VN_AS(m_procp->user3p(), Active);
                actp->addStmtsp(finalp);
            }
        } else {
            finalp = VN_AS(varrefp->varScopep()->user4p(), AlwaysPost);
            if (finalp) {
                AstActive* const oldactivep = VN_AS(finalp->user2p(), Active);
                checkActivePost(varrefp, oldactivep);
                if (setinitp) oldactivep->addStmtsp(setinitp);
            } else {  // first time we've dealt with this memory
                finalp = new AstAlwaysPost{nodep->fileline(), nullptr /*sens*/, nullptr /*body*/};
                UINFO(9, "     Created " << finalp << endl);
                AstActive* const newactp = createActive(varrefp);
                newactp->addStmtsp(finalp);
                varrefp->varScopep()->user4p(finalp);
                finalp->user2p(newactp);
                if (setinitp) newactp->addStmtsp(setinitp);
            }
        }
        AstIf* postLogicp;
        if (finalp->user3p() == setvscp) {
            // Optimize as above; if sharing Vdlyvset *ON SAME VARIABLE*,
            // we can share the IF statement too
            postLogicp = VN_AS(finalp->user4p(), If);
            UASSERT_OBJ(postLogicp, nodep,
                        "Delayed assignment misoptimized; prev var found w/o associated IF");
        } else {
            postLogicp = new AstIf{nodep->fileline(),
                                   new AstVarRef{nodep->fileline(), setvscp, VAccess::READ}};
            UINFO(9, "     Created " << postLogicp << endl);
            finalp->addStmtsp(postLogicp);
            finalp->user3p(setvscp);  // Remember IF's vset variable
            finalp->user4p(postLogicp);  // and the associated IF, as we may be able to reuse it
        }
        postLogicp->addThensp(new AstAssign{nodep->fileline(), selectsp, valreadp});
        if (m_inSuspendableOrFork) {
            FileLine* const flp = nodep->fileline();
            postLogicp->addThensp(new AstAssign{flp, new AstVarRef{flp, setvscp, VAccess::WRITE},
                                                new AstConst{flp, 0}});
        }
        return newlhsp;
    }

    // VISITORS
    void visit(AstNetlist* nodep) override {
        // VV*****  We reset all userp() on the netlist
        m_modVarMap.clear();
        iterateChildren(nodep);
    }
    void visit(AstScope* nodep) override {
        UINFO(4, " MOD   " << nodep << endl);
        AstNode::user3ClearTree();
        iterateChildren(nodep);
    }
    void visit(AstCFunc* nodep) override {
        VL_RESTORER(m_cfuncp);
        {
            m_cfuncp = nodep;
            iterateChildren(nodep);
        }
    }
    void visit(AstActive* nodep) override {
        m_activep = nodep;
        VL_RESTORER(m_inInitial);
        {
            AstSenTree* const senTreep = nodep->sensesp();
            m_inInitial = senTreep->hasStatic() || senTreep->hasInitial();
            // Two sets to same variable in different actives must use different vars.
            AstNode::user3ClearTree();
            iterateChildren(nodep);
        }
    }
    void visit(AstNodeProcedure* nodep) override {
        VL_RESTORER(m_inSuspendableOrFork);
        m_inSuspendableOrFork = nodep->isSuspendable();
        m_procp = nodep;
        m_timingDomains.clear();
        iterateChildren(nodep);
        m_procp = nullptr;
        if (m_timingDomains.empty()) return;
        if (auto* const actp = VN_AS(nodep->user3p(), Active)) {
            // Merge all timing domains (and possibly the active's domain) to create a sentree for
            // the post logic
            // TODO: allow multiple sentrees per active, so we don't have to merge them and create
            // a new trigger
            auto* clockedDomain
                = actp->sensesp()->hasClocked() ? actp->sensesp()->cloneTree(false) : nullptr;
            for (auto* const domainp : m_timingDomains) {
                if (!clockedDomain) {
                    clockedDomain = domainp->cloneTree(false);
                } else {
                    clockedDomain->addSensesp(domainp->sensesp()->cloneTree(true));
                    clockedDomain->multi(true);  // Comment that it was made from multiple domains
                }
            }
            // We cannot constify the sentree using V3Const as user1-5 is already taken up by
            // V3Delayed
            actp->sensesp(clockedDomain);
            actp->sensesStorep(clockedDomain);
        }
    }
    void visit(AstFork* nodep) override {
        VL_RESTORER(m_inSuspendableOrFork);
        m_inSuspendableOrFork = true;
        iterateChildren(nodep);
    }
    void visit(AstCAwait* nodep) override { m_timingDomains.insert(nodep->sensesp()); }
    void visit(AstFireEvent* nodep) override {
        UASSERT_OBJ(v3Global.hasEvents(), nodep, "Inconsistent");
        FileLine* const flp = nodep->fileline();
        if (nodep->isDelayed()) {
            AstVarRef* const vrefp = VN_AS(nodep->operandp(), VarRef);
            vrefp->unlinkFrBack();
            const string newvarname = (string("__Vdly__") + vrefp->varp()->shortName());
            AstVarScope* const dlyvscp = createVarSc(vrefp->varScopep(), newvarname, 1, nullptr);

            const auto dlyRef = [=](VAccess access) {
                return new AstVarRef{flp, dlyvscp, access};
            };

            AstAssignPre* const prep = new AstAssignPre{flp, dlyRef(VAccess::WRITE),
                                                        new AstConst{flp, AstConst::BitFalse{}}};
            AstAlwaysPost* const postp = new AstAlwaysPost{flp, nullptr, nullptr};
            {
                AstIf* const ifp = new AstIf{flp, dlyRef(VAccess::READ)};
                postp->addStmtsp(ifp);
                AstCMethodHard* const callp = new AstCMethodHard{flp, vrefp, "fire"};
                callp->dtypeSetVoid();
                ifp->addThensp(callp->makeStmt());
            }

            AstActive* const activep = createActive(nodep);
            activep->addStmtsp(prep);
            activep->addStmtsp(postp);

            AstAssign* const assignp = new AstAssign{flp, dlyRef(VAccess::WRITE),
                                                     new AstConst{flp, AstConst::BitTrue{}}};
            nodep->replaceWith(assignp);
        } else {
            AstCMethodHard* const callp
                = new AstCMethodHard{flp, nodep->operandp()->unlinkFrBack(), "fire"};
            callp->dtypeSetVoid();
            nodep->replaceWith(callp->makeStmt());
        }
        nodep->deleteTree();
    }
    void visit(AstAssignDly* nodep) override {
        VL_RESTORER(m_inDly);
        VL_RESTORER(m_nextDlyp);
        m_inDly = true;
        m_nextDlyp
            = VN_CAST(nodep->nextp(), AssignDly);  // Next assignment in same block, maybe nullptr.
        if (m_cfuncp) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: Delayed assignment inside public function/task");
        }
        UASSERT_OBJ(m_procp, nodep, "Delayed assignment not under process");
        const bool isArray = VN_IS(nodep->lhsp(), ArraySel)
                             || (VN_IS(nodep->lhsp(), Sel)
                                 && VN_IS(VN_AS(nodep->lhsp(), Sel)->fromp(), ArraySel));
        // Route compatible packed delayed writes through createDlyOnSet, which
        // commits only the written select under a flag. This is what makes
        // mixed blocking/non-blocking writes to disjoint bits safe: the
        // commit can never clobber bits it did not write. Whole-variable and
        // nested-select writes keep the shadow-variable scheme; once a
        // variable uses one scheme its later delayed writes must match.
        AstVarRef* baseRefp = nullptr;
        for (AstNodeExpr* selp = nodep->lhsp(); selp;) {
            if (AstVarRef* const refp = VN_CAST(selp, VarRef)) {
                baseRefp = refp;
                break;
            }
            if (AstSel* const s = VN_CAST(selp, Sel)) {
                selp = s->fromp();
                continue;
            }
            if (AstArraySel* const a = VN_CAST(selp, ArraySel)) {
                selp = a->fromp();
                continue;
            }
            break;
        }
        AstVarScope* const wvscp = baseRefp ? baseRefp->varScopep() : nullptr;
        const bool packedSel = VN_IS(nodep->lhsp(), Sel)
                               && VN_IS(VN_AS(nodep->lhsp(), Sel)->fromp(), VarRef);
        const bool onSetCompat = isArray || packedSel || VN_IS(nodep->lhsp(), VarRef);
        if (wvscp && m_dlyOnSetVars.count(wvscp) && !onSetCompat) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: Delayed assignment with inconsistent select depth "
                              "for variable: "
                              << wvscp->varp()->prettyNameQ());
        }
        const bool useOnSet
            = wvscp
              && (m_inSuspendableOrFork || isArray || m_dlyOnSetVars.count(wvscp)
                  || (packedSel && !m_simpleDlyVars.count(wvscp)));
        if (m_inLoop && isArray && !m_inSuspendableOrFork && rewriteLoopQueue(nodep)) {
            return;
        }
        if (useOnSet) {
            if (wvscp) m_dlyOnSetVars.insert(wvscp);
            AstNodeExpr* const lhsp = nodep->lhsp();
            AstNodeExpr* const newlhsp = createDlyOnSet(nodep, lhsp);
            if (m_inLoop && isArray) {
                nodep->v3warn(BLKLOOPINIT, "Unsupported: Delayed assignment to array inside for "
                                           "loops (non-delayed is ok - see docs)");
            }
            const AstBasicDType* const basicp = lhsp->dtypep()->basicp();
            if (basicp && basicp->isEvent()) {
                nodep->v3warn(E_UNSUPPORTED, "Unsupported: event arrays");
            }
            if (newlhsp) {
                if (nodep->lhsp()) nodep->lhsp()->unlinkFrBack();
                nodep->lhsp(newlhsp);
            } else {
                VL_DO_DANGLING(pushDeletep(nodep->unlinkFrBack()), nodep);
            }
            if (!lhsp->backp()) VL_DO_DANGLING(pushDeletep(lhsp), lhsp);
        } else {
            if (wvscp) m_simpleDlyVars.insert(wvscp);
            iterateChildren(nodep);
        }
    }

    void visit(AstVarRef* nodep) override {
        if (!nodep->user2Inc()) {  // Not done yet
            if (m_inDly && nodep->access().isWriteOrRW()) {
                UINFO(4, "AssignDlyVar: " << nodep << endl);
                // Only a whole-variable LHS gets a precise commit on the
                // shadow scheme (the NBA value wins on every bit); a partial
                // select would be committed by a full-variable copy.
                const AstNode* const assignp = containingAssignment(nodep);
                const bool wholeLhs = VN_IS(assignp, NodeAssign)
                                      && VN_AS(assignp, NodeAssign)->lhsp() == nodep;
                markVarUsage(nodep, true, wholeLhs);
                UASSERT_OBJ(m_activep, nodep, "<= not under sensitivity block");
                UASSERT_OBJ(!nodep->access().isRW(), nodep, "<= on read+write method");
                if (!m_activep->hasClocked()) {
                    nodep->v3error("Internal: Blocking <= assignment in non-clocked block, should "
                                   "have converted in V3Active");
                }
                AstVarScope* const oldvscp = nodep->varScopep();
                UASSERT_OBJ(oldvscp, nodep, "Var didn't get varscoped in V3Scope.cpp");
                AstVarScope* dlyvscp = VN_AS(oldvscp->user1p(), VarScope);
                if (dlyvscp) {  // Multiple use of delayed variable
                    AstActive* const oldactivep = VN_AS(dlyvscp->user2p(), Active);
                    checkActivePost(nodep, oldactivep);
                }
                if (!dlyvscp) {  // First use of this delayed variable
                    const string newvarname = (string("__Vdly__") + nodep->varp()->shortName());
                    dlyvscp = createVarSc(oldvscp, newvarname, 0, nullptr);
                    AstNodeAssign* const prep = new AstAssignPre{
                        nodep->fileline(),
                        new AstVarRef{nodep->fileline(), dlyvscp, VAccess::WRITE},
                        new AstVarRef{nodep->fileline(), oldvscp, VAccess::READ}};
                    AstNodeAssign* const postp = new AstAssignPost{
                        nodep->fileline(),
                        new AstVarRef{nodep->fileline(), oldvscp, VAccess::WRITE},
                        new AstVarRef{nodep->fileline(), dlyvscp, VAccess::READ}};
                    postp->lhsp()->user2(true);  // Don't detect this assignment
                    oldvscp->user1p(dlyvscp);  // So we can find it later
                    // Make new ACTIVE with identical sensitivity tree
                    AstActive* const newactp = createActive(nodep);
                    dlyvscp->user2p(newactp);
                    newactp->addStmtsp(prep);  // Add to FRONT of statements
                    newactp->addStmtsp(postp);
                }
                AstVarRef* const newrefp
                    = new AstVarRef{nodep->fileline(), dlyvscp, VAccess::WRITE};
                newrefp->user2(true);  // No reason to do it again
                nodep->replaceWith(newrefp);
                VL_DO_DANGLING(pushDeletep(nodep), nodep);
            } else if (!m_inDly && nodep->access().isWriteOrRW()) {
                // UINFO(9, "NBA " << nodep << endl);
                if (!m_inInitial) {
                    UINFO(4, "AssignNDlyVar: " << nodep << endl);
                    markVarUsage(nodep, false);
                }
            }
        }
    }

    void visit(AstNodeReadWriteMem* nodep) override {
        VL_RESTORER(m_ignoreBlkAndNBlk);
        m_ignoreBlkAndNBlk = true;  // $readmem/$writemem often used in mem models
        // so we will suppress BLKANDNBLK warnings
        iterateChildren(nodep);
    }

    void visit(AstNodeFor* nodep) override {  // LCOV_EXCL_LINE
        nodep->v3fatalSrc(
            "For statements should have been converted to while statements in V3Begin");
    }
    void visit(AstWhile* nodep) override {
        VL_RESTORER(m_inLoop);
        VL_RESTORER(m_loopTrips);
        {
            m_inLoop = true;
            ++m_loopLevel;
            const int trips = nodep->unrollTrips();
            m_loopTrips = (trips > 0 && m_loopTrips > 0) ? m_loopTrips * trips : 0;
            iterateChildren(nodep);
            closeQueues(m_loopLevel);
            --m_loopLevel;
        }
    }

    //--------------------
    void visit(AstNode* nodep) override { iterateChildren(nodep); }

public:
    // CONSTRUCTORS
    explicit DelayedVisitor(AstNetlist* nodep) {
        // A flagged select saves only one index/value per syntactic NBA. A
        // rolled loop can execute that site repeatedly before the post region.
        // Choose the accumulating shadow before lowering ANY write to the
        // packed variable, including selects preceding the loop.
        nodep->foreach([&](AstWhile* loopp) {
            loopp->foreach([&](AstAssignDly* dlyp) {
                if (AstSel* const selp = VN_CAST(dlyp->lhsp(), Sel)) {
                    if (AstVarRef* const refp = VN_CAST(selp->fromp(), VarRef)) {
                        m_simpleDlyVars.insert(refp->varScopep());
                    }
                }
            });
        });
        iterate(nodep);
    }
    ~DelayedVisitor() override {
        V3Stats::addStat("Optimizations, Delayed shared-sets", m_statSharedSet);
        V3Stats::addStat("Optimizations, Delayed array-loop queues", m_statArrayQueues);
        V3Stats::addStat("Optimizations, Delayed array-loop queue stmts", m_statArrayQueueStmts);
    }
};

//######################################################################
// Delayed class functions

void V3Delayed::delayedAll(AstNetlist* nodep) {
    UINFO(2, __FUNCTION__ << ": " << endl);
    { DelayedVisitor{nodep}; }  // Destruct before checking
    V3Global::dumpCheckGlobalTree("delayed", 0, dumpTree() >= 3);
}
