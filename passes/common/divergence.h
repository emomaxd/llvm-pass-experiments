#pragma once
// Minimal wave divergence analysis, shared across GPU passes.
// Header-only: include directly, no separate compilation unit.
//
// A value is DIVERGENT if it may differ across lanes of a wavefront.
// Two propagation rules:
//   Data:    any instruction with a divergent operand is divergent.
//   Control: if a branch condition is divergent, phi nodes at the
//            reconvergence point (IPD) are divergent regardless of their
//            incoming values — because the "choice" of path was per-lane.

#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"

using namespace llvm;

// Returns true if v is a per-lane value by origin (thread ID intrinsic or
// argument with a "tid/lane/thread" name pattern).
static bool isDivSeed(Value *v) {
    if (auto *call = dyn_cast<CallBase>(v)) {
        Function *f = call->getCalledFunction();
        if (!f) return true; // indirect call → conservative
        StringRef n = f->getName();
        return n.contains("workitem.id") || n.contains("thread_id") ||
               n.contains("get_local_id") || n.contains("tid") ||
               n.contains("lane_id");
    }
    if (auto *arg = dyn_cast<Argument>(v)) {
        StringRef n = arg->getName();
        return n.contains_insensitive("tid") ||
               n.contains_insensitive("lane") ||
               n.contains_insensitive("thread");
    }
    return false;
}

static SmallPtrSet<Value *, 32>
computeDivergence(Function &F, PostDominatorTree &PDT) {
    SmallPtrSet<Value *, 32> div;

    // Seed from thread ID sources.
    for (Argument &A : F.args())
        if (isDivSeed(&A)) div.insert(&A);
    for (BasicBlock &B : F)
        for (Instruction &I : B)
            if (isDivSeed(&I)) div.insert(&I);

    // Control divergence: divergent branch → phis at IPD are divergent.
    // A divergent branch splits lanes; the phi that merges the paths at
    // the reconvergence point sees different values depending on which path
    // each lane took, so it must be treated as divergent.
    for (BasicBlock &B : F) {
        // 2 successors = conditional branch. Operand 0 is the i1 condition
        // for br, and BranchInst is the only 2-successor terminator in LLVM IR.
        Instruction *term = B.getTerminator();
        if (term->getNumSuccessors() != 2) continue;
        Value *cond = term->getOperand(0);
        if (isa<BasicBlock>(cond)) continue; // safety: skip if not a value
        if (!div.count(cond)) continue;
        auto *node = PDT.getNode(&B);
        if (!node || !node->getIDom()) continue;
        BasicBlock *ipd = node->getIDom()->getBlock();
        if (!ipd) continue;
        for (Instruction &I : *ipd) {
            if (!isa<PHINode>(&I)) break;
            div.insert(&I);
        }
    }

    // Data propagation: forward until fixpoint.
    bool changed = true;
    while (changed) {
        changed = false;
        for (BasicBlock &B : F)
            for (Instruction &I : B) {
                if (div.count(&I) || I.isTerminator()) continue;
                for (Use &U : I.operands())
                    if (div.count(U.get())) {
                        div.insert(&I); changed = true; break;
                    }
            }
    }
    return div;
}
