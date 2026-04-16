#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"

using namespace llvm;

namespace {

struct LogOpPass : public PassInfoMixin<LogOpPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
        LLVMContext &Ctx = F.getContext();
        FunctionCallee logFunc = F.getParent()->getOrInsertFunction(
            "logop", Type::getVoidTy(Ctx), Type::getInt32Ty(Ctx));

        bool changed = false;
        for (auto &B : F) {
            for (auto &I : B) {
                if (auto *op = dyn_cast<BinaryOperator>(&I)) {
                    IRBuilder<> builder(op->getNextNode());
                    Value *val = builder.CreateIntCast(op, Type::getInt32Ty(Ctx), true);
                    builder.CreateCall(logFunc, {val});
                    changed = true;
                }
            }
        }
        return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        .APIVersion = LLVM_PLUGIN_API_VERSION,
        .PluginName = "LogOp pass",
        .PluginVersion = "v0.1",
        .RegisterPassBuilderCallbacks = [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "logop") {
                        FPM.addPass(LogOpPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
