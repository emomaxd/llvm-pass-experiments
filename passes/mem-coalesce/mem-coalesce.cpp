// Memory Coalescing Analysis for GPU kernels.
//
// On GCN/RDNA (and NVIDIA), a wavefront's 64 (or 32) memory accesses are
// grouped into cache line transactions. If adjacent lanes access adjacent
// addresses, all 64 accesses fit in one (or a few) transactions. If lanes
// access scattered addresses, each needs its own transaction — 64× slower.
//
// Access patterns (ranked best→worst):
//
//   BROADCAST    All lanes use the same address (uniform ptr). One cache line,
//                result broadcast to all lanes via SMEM or scalar cache.
//                Example: constant buffer, uniform index.
//
//   COALESCED    Lane i accesses base + i * sizeof(T). Adjacent lanes, adjacent
//                addresses. Entire wavefront covered in one or two transactions.
//                Example: global array[tid].
//
//   STRIDED-k    Lane i accesses base + i * k * sizeof(T), k > 1. Accesses
//                skip k-1 elements between lanes. k cache lines needed.
//                Example: accessing every k-th element, or column of a row-major
//                matrix (k = width).
//
//   RANDOM       Address depends on divergent data (e.g., indirect access via
//                divergent index). Worst case: 64 separate transactions.
//                Example: scatter/gather, hash table lookup.
//
// This pass classifies each load/store by analyzing its address GEP chain:
//   - If the innermost (last) GEP index is divergent: COALESCED (stride-1).
//   - If a non-innermost GEP index is divergent: STRIDED (stride = inner extent).
//   - If no GEP index is divergent but the base pointer is: RANDOM (unknown).
//   - If fully uniform: BROADCAST.
//
// Limitations: only direct GEP chains are analyzed. PHI'd or select'd
// pointers fall back to UNKNOWN. For full analysis, use SCEV-based stride
// detection.
//
// Usage:
//   opt -load-pass-plugin=passes/mem-coalesce/MemCoalescePass.so \
//       -passes="function(mem-coalesce)" input.ll -disable-output

#include "../common/divergence.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

enum class Access { BROADCAST, COALESCED, STRIDED, RANDOM, UNKNOWN };

static const char *accStr(Access a) {
    switch (a) {
    case Access::BROADCAST: return "BROADCAST";
    case Access::COALESCED: return "COALESCED";
    case Access::STRIDED:   return "STRIDED";
    case Access::RANDOM:    return "RANDOM";
    case Access::UNKNOWN:   return "UNKNOWN";
    }
    return "?";
}

// Walk through GEPs, extracting the deepest (innermost) divergent index.
// 'innermost' = the last index in the last GEP in the chain, since it has
// stride 1 relative to the element type (adjacent elements in memory).
// Returns true if v is a product of a divergent value and something non-trivial
// (i.e., it's a divergent value scaled by a non-1 factor → strided).
static bool isScaledDivergent(Value *v, const SmallPtrSet<Value *, 32> &div) {
    auto *mul = dyn_cast<BinaryOperator>(v);
    if (!mul || mul->getOpcode() != Instruction::Mul) return false;
    // mul(div, uniform) or mul(uniform, div) → stride > 1
    bool l = div.count(mul->getOperand(0));
    bool r = div.count(mul->getOperand(1));
    return (l && !r) || (!l && r); // one divergent, one uniform (the stride)
}

static Access classifyPtr(Value *ptr, const SmallPtrSet<Value *, 32> &div) {
    while (auto *bc = dyn_cast<BitCastInst>(ptr))
        ptr = bc->getOperand(0);

    auto *gep = dyn_cast<GetElementPtrInst>(ptr);
    if (!gep)
        return div.count(ptr) ? Access::RANDOM : Access::BROADCAST;

    unsigned nIdx = gep->getNumIndices();
    for (int i = (int)nIdx - 1; i >= 0; i--) {
        Value *idx = gep->getOperand(i + 1);
        if (!div.count(idx)) continue;
        if (i != (int)nIdx - 1)
            return Access::STRIDED; // outer divergent index → stride > element size
        // Innermost: check if the index itself is a scaled divergent value
        // e.g., tid * row_width → strided despite being the last GEP index
        if (isScaledDivergent(idx, div))
            return Access::STRIDED;
        return Access::COALESCED;
    }

    return classifyPtr(gep->getPointerOperand(), div);
}

struct MemCoalescePass : public PassInfoMixin<MemCoalescePass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        auto &PDT = AM.getResult<PostDominatorTreeAnalysis>(F);
        auto div  = computeDivergence(F, PDT);

        int counts[5] = {};
        errs() << "=== mem-coalesce: " << F.getName() << " ===\n";

        for (BasicBlock &B : F) {
            for (Instruction &I : B) {
                Value *ptr = nullptr;
                bool isStore = false;
                if (auto *ld = dyn_cast<LoadInst>(&I))       ptr = ld->getPointerOperand();
                else if (auto *st = dyn_cast<StoreInst>(&I)) { ptr = st->getPointerOperand(); isStore = true; }
                else continue;

                Access acc = classifyPtr(ptr, div);
                counts[(int)acc]++;

                errs() << "  " << (isStore ? "store" : "load ")
                       << "  " << I.getName()
                       << "  " << accStr(acc);
                if (acc == Access::STRIDED)
                    errs() << "  ← column-major or stride>1, check loop order";
                if (acc == Access::RANDOM)
                    errs() << "  ← scatter/gather, 64x txns worst case";
                errs() << "\n";
            }
        }

        errs() << "  summary: "
               << counts[(int)Access::COALESCED] << " coalesced, "
               << counts[(int)Access::BROADCAST]  << " broadcast, "
               << counts[(int)Access::STRIDED]    << " strided, "
               << counts[(int)Access::RANDOM]     << " random, "
               << counts[(int)Access::UNKNOWN]    << " unknown\n";

        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "MemCoalesce pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "mem-coalesce") {
                        FPM.addPass(MemCoalescePass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
