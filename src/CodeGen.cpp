#include "CodeGen.h"
#include "vastnova_types.h"
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Support/Casting.h>
#include <sstream>
#include <map>
#include <set>
#include <vector>
#include <memory>
#include <climits>
#include <string>
#include <optional>
#include <functional>

static_assert(LLVM_VERSION_MAJOR == 18, "VastNova requires LLVM 18");

namespace vastnova {

class LLVMCodeGen {
    struct Symbol {
        bool isConst = false;
        llvm::Value* storage = nullptr;
        llvm::Constant* constant = nullptr;
        llvm::Value* ownedFlag = nullptr;
        llvm::Value* stringCapacity = nullptr;
        TypeInfo type;
    };
    struct ExprResult {
        llvm::Value* value = nullptr;
        TypeInfo type;
        bool fresh = false;
    };

    llvm::LLVMContext context;
    std::unique_ptr<llvm::Module> module;
    std::unique_ptr<llvm::IRBuilder<>> builder;
    llvm::Function* currentFunction = nullptr;
    std::vector<std::map<std::string, Symbol>> scopes;
    std::vector<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>> loopStack;
    std::map<std::string, TypeInfo> functionReturnTypes;
    std::map<std::string, std::vector<TypeInfo>> functionParamTypes;
    std::map<std::string, llvm::Constant*> formatCache;
    llvm::Constant* emptyString = nullptr;
    std::set<std::string> appendSafeVars;
    std::map<std::string, std::pair<llvm::Value*, llvm::Value*>>
        preparedAppendState;
    std::string currentReturnType;
    TypeInfo currentReturnInfo;
    bool inMain = true;
    bool hadError = false;
    bool quadMathDeclared = false;
    std::string currentFile;
    int currentLine = 0;
    int currentColumn = 0;

    struct ScopedLocation {
        LLVMCodeGen& codegen;
        std::string file;
        int line;
        int column;
        ScopedLocation(LLVMCodeGen& cg, const ASTNode* node)
            : codegen(cg), file(cg.currentFile), line(cg.currentLine),
              column(cg.currentColumn) {
            if (!node) return;
            codegen.currentFile = node->file;
            codegen.currentLine = node->line;
            codegen.currentColumn = node->column;
        }
        ~ScopedLocation() {
            codegen.currentFile = file;
            codegen.currentLine = line;
            codegen.currentColumn = column;
        }
    };

public:
    LLVMCodeGen() : module(std::make_unique<llvm::Module>("vastnova", context)),
                    builder(std::make_unique<llvm::IRBuilder<>>(context)) {
        std::string triple = llvm::sys::getDefaultTargetTriple();
        module->setTargetTriple(triple);
        llvm::InitializeNativeTarget();
        std::string targetError;
        const llvm::Target* target =
            llvm::TargetRegistry::lookupTarget(triple, targetError);
        if (target) {
            llvm::TargetOptions options;
            std::unique_ptr<llvm::TargetMachine> machine(
                target->createTargetMachine(triple, "generic", "",
                                            options, std::nullopt));
            if (machine) module->setDataLayout(machine->createDataLayout());
        }
    }

    std::string generate(const Program& prog) {
        std::vector<const FunctionDecl*> funcs;
        std::vector<const ASTNode*> mainStmts;
        for (auto& s : prog.statements) {
            if (s->type == NodeType::FunctionDecl)
                funcs.push_back(static_cast<const FunctionDecl*>(s.get()));
            else
                mainStmts.push_back(s.get());
        }

        llvm::FunctionType* mainType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context), false);
        currentFunction = llvm::Function::Create(
            mainType, llvm::Function::ExternalLinkage, "main", module.get());

        std::vector<const FunctionDecl*> validFuncs;
        std::set<std::string> declaredFunctions;

        for (auto* f : funcs) {
            ScopedLocation guard(*this, f);
            if (f->name == "main") {
                error("function name 'main' is reserved");
                continue;
            }
            if (!declaredFunctions.insert(f->name).second) {
                error("duplicate function '" + f->name + "'");
                continue;
            }
            std::vector<llvm::Type*> paramTys;
            std::vector<TypeInfo> paramInfos;
            bool badParam = false;
            for (auto& p : f->params) {
                TypeInfo pt;
                std::string parseError;
                if (!parseTypeInfo(p.type, pt, parseError)) {
                    error(parseError);
                    badParam = true;
                    break;
                }
                if (pt.kind == TypeInfo::Void) {
                    error("parameter '" + p.name + "' of function '" + f->name +
                          "' cannot be void");
                    badParam = true;
                    break;
                }
                paramInfos.push_back(pt);
                paramTys.push_back(llvmTypeFor(pt));
            }
            if (badParam) continue;
            TypeInfo retInfo;
            std::string retError;
            if (!parseTypeInfo(f->returnType, retInfo, retError)) {
                error(retError);
                continue;
            }
            llvm::Type* retTy = llvmTypeFor(retInfo);
            auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
            if (!module->getFunction(f->name)) {
                llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage,
                                       f->name, module.get());
            }
            functionReturnTypes[f->name] = retInfo;
            functionParamTypes[f->name] = paramInfos;
            validFuncs.push_back(f);
        }

        llvm::BasicBlock* mainEntry =
            llvm::BasicBlock::Create(context, "entry", currentFunction);
        builder->SetInsertPoint(mainEntry);

        declarePrintf();
        declareStringFunctions();
        declareRuntimeFunctions();

        currentReturnType = "void";
        currentReturnInfo = TypeInfo::voidType();
        inMain = true;
        pushScope();
        computeAppendSafeVars(mainStmts, funcs, appendSafeVars);
        prepareAppendState();
        for (auto* s : mainStmts) compileStmt(s);
        if (!builder->GetInsertBlock()->getTerminator())
            builder->CreateRet(
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0));

        inMain = false;
        for (auto* f : validFuncs) {
            ScopedLocation guard(*this, f);
            auto* fn = module->getFunction(f->name);
            auto* bb = llvm::BasicBlock::Create(context, "entry", fn);

            auto savedLoopStack = std::move(loopStack);
            auto* savedFunction = currentFunction;
            auto  savedRetType  = currentReturnType;
            auto  savedRetInfo  = currentReturnInfo;

            loopStack.clear();
            currentFunction = fn;
            currentReturnType = f->returnType;
            currentReturnInfo = functionReturnTypes[f->name];

            builder->SetInsertPoint(bb);
            pushScope();
            {
                std::vector<const ASTNode*> functionRoots;
                auto* bodyBlock = static_cast<Block*>(f->body.get());
                if (bodyBlock) {
                    for (auto& statement : bodyBlock->statements)
                        functionRoots.push_back(statement.get());
                }
                std::vector<const FunctionDecl*> noExcluded;
                computeAppendSafeVars(functionRoots, noExcluded,
                                      appendSafeVars);
                prepareAppendState();
            }

            auto argIt = fn->arg_begin();
            size_t paramIndex = 0;
            for (auto& p : f->params) {
                const TypeInfo& pt = functionParamTypes[f->name][paramIndex++];
                llvm::Type* pty = llvmTypeFor(pt);
                auto* alloca = createEntryAlloca(pty, p.name);
                builder->CreateStore(&*argIt, alloca);
                declareVar(p.name, alloca, pt);
                ++argIt;
            }

            auto* body = static_cast<Block*>(f->body.get());
            if (body) {
                for (auto& s : body->statements) compileStmt(s.get());
            }

            if (!builder->GetInsertBlock()->getTerminator()) {
                if (f->returnType != "void" &&
                    isReachableFrom(bb, builder->GetInsertBlock())) {
                    warn("function '" + f->name +
                         "' may not return a value on all paths");
                }
                addDefaultReturn(currentReturnInfo);
            }

            popScope();
            loopStack = std::move(savedLoopStack);
            currentFunction = savedFunction;
            currentReturnType = savedRetType;
            currentReturnInfo = savedRetInfo;

            llvm::EliminateUnreachableBlocks(*fn);
        }

        if (hadError) {
            throw std::runtime_error("code generation failed");
        }
        llvm::Function* mainFn = module->getFunction("main");
        if (mainFn) llvm::EliminateUnreachableBlocks(*mainFn);
        pruneUnusedDeclarations();
        if (llvm::verifyModule(*module, &llvm::errs())) {
            error("module verification failed");
        }
        if (hadError) {
            throw std::runtime_error("code generation failed");
        }

        std::string ir;
        llvm::raw_string_ostream stream(ir);
        module->print(stream, nullptr);
        return ir;
    }

private:
    void printLocation(const char* kind, const std::string& msg) {
        llvm::errs() << kind << ": ";
        if (!currentFile.empty()) llvm::errs() << currentFile << ":";
        if (currentLine > 0)
            llvm::errs() << currentLine << ":" << currentColumn << ": ";
        llvm::errs() << msg << "\n";
    }

    void error(const std::string& msg) {
        printLocation("Error", msg);
        hadError = true;
    }

    void warn(const std::string& msg) {
        printLocation("Warning", msg);
    }

    void pushScope() { scopes.emplace_back(); }
    void popScope() {
        if (!scopes.empty()) scopes.pop_back();
    }

    const Symbol* lookupSymbol(const std::string& name) const {
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) return &found->second;
        }
        return nullptr;
    }

    llvm::Value* lookupVar(const std::string& name) const {
        const Symbol* symbol = lookupSymbol(name);
        if (!symbol || symbol->isConst) return nullptr;
        return symbol->storage;
    }

    TypeInfo lookupVarType(const std::string& name) const {
        const Symbol* symbol = lookupSymbol(name);
        if (!symbol || symbol->isConst) return TypeInfo{};
        return symbol->type;
    }

    llvm::Constant* lookupConst(const std::string& name) const {
        const Symbol* symbol = lookupSymbol(name);
        if (!symbol || !symbol->isConst) return nullptr;
        return symbol->constant;
    }

    TypeInfo lookupConstType(const std::string& name) const {
        const Symbol* symbol = lookupSymbol(name);
        if (!symbol || !symbol->isConst) return TypeInfo{};
        return symbol->type;
    }

    bool declareVar(const std::string& name, llvm::Value* storage,
                    const TypeInfo& type) {
        if (scopes.empty()) return false;
        auto& cur = scopes.back();
        if (cur.count(name)) {
            error("variable '" + name + "' already declared in this scope");
            return false;
        }
        Symbol symbol;
        symbol.storage = storage;
        symbol.type = type;
        cur[name] = symbol;
        return true;
    }

    bool declareConst(const std::string& name, llvm::Constant* c,
                      const TypeInfo& type) {
        if (scopes.empty()) return false;
        auto& cur = scopes.back();
        if (cur.count(name)) {
            error("constant '" + name + "' already declared in this scope");
            return false;
        }
        Symbol symbol;
        symbol.isConst = true;
        symbol.constant = c;
        symbol.type = type;
        cur[name] = symbol;
        return true;
    }

    void attachAppendState(const std::string& name, llvm::Value* flag,
                           llvm::Value* capacity) {
        if (scopes.empty()) return;
        auto found = scopes.back().find(name);
        if (found == scopes.back().end()) return;
        found->second.ownedFlag = flag;
        found->second.stringCapacity = capacity;
    }

    void prepareAppendState() {
        preparedAppendState.clear();
        for (const auto& name : appendSafeVars) {
            auto* ownedFlag = createEntryAlloca(
                llvm::Type::getInt1Ty(context), "owned_flag");
            auto* capacity = createEntryAlloca(
                llvm::Type::getInt64Ty(context), "string_capacity");
            builder->CreateStore(llvm::ConstantInt::getFalse(context),
                                 ownedFlag);
            builder->CreateStore(
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0),
                capacity);
            preparedAppendState[name] = {ownedFlag, capacity};
        }
    }

    void emitFreeIfOwned(llvm::Value* pointer, llvm::Value* ownedFlag) {
        llvm::BasicBlock* freeBB = llvm::BasicBlock::Create(
            context, "string_free", currentFunction);
        llvm::BasicBlock* continueBB = llvm::BasicBlock::Create(
            context, "string_free_continue", currentFunction);
        builder->CreateCondBr(ownedFlag, freeBB, continueBB);
        builder->SetInsertPoint(freeBB);
        builder->CreateCall(module->getFunction("free"), {pointer});
        builder->CreateBr(continueBB);
        builder->SetInsertPoint(continueBB);
    }

    void emitSelfAppend(llvm::Value* storage, llvm::Value* suffix,
                        llvm::Value* flagPtr, llvm::Value* capacityPtr) {
        llvm::Value* base =
            builder->CreateLoad(getInt8PtrTy(), storage, "append_base");
        llvm::Value* owned =
            builder->CreateLoad(llvm::Type::getInt1Ty(context), flagPtr,
                                "append_owned");
        llvm::BasicBlock* ownedBB = llvm::BasicBlock::Create(
            context, "append_owned", currentFunction);
        llvm::BasicBlock* newBB = llvm::BasicBlock::Create(
            context, "append_new", currentFunction);
        llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(
            context, "append_done", currentFunction);
        builder->CreateCondBr(owned, ownedBB, newBB);

        builder->SetInsertPoint(newBB);
        auto* newValue = concatStrings(base, suffix);
        auto* newLength = builder->CreateCall(
            module->getFunction("strlen"), {newValue}, "append_new_len");
        auto* newCapacity = builder->CreateAdd(
            newLength, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1),
            "append_new_capacity");
        builder->CreateStore(newValue, storage);
        builder->CreateStore(newCapacity, capacityPtr);
        builder->CreateStore(llvm::ConstantInt::getTrue(context), flagPtr);
        builder->CreateBr(doneBB);

        builder->SetInsertPoint(ownedBB);
        auto* baseLength = builder->CreateCall(
            module->getFunction("strlen"), {base}, "append_base_len");
        auto* suffixLength = builder->CreateCall(
            module->getFunction("strlen"), {suffix}, "append_suffix_len");
        auto* needed = builder->CreateAdd(
            builder->CreateAdd(baseLength, suffixLength),
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1),
            "append_needed");
        auto* capacity = builder->CreateLoad(
            llvm::Type::getInt64Ty(context), capacityPtr, "append_capacity");
        auto* needGrow = builder->CreateICmpUGT(
            needed, capacity, "append_need_grow");
        llvm::BasicBlock* growBB = llvm::BasicBlock::Create(
            context, "append_grow", currentFunction);
        llvm::BasicBlock* appendBB = llvm::BasicBlock::Create(
            context, "append_strcat", currentFunction);
        builder->CreateCondBr(needGrow, growBB, appendBB);

        builder->SetInsertPoint(growBB);
        auto* doubled = builder->CreateMul(
            capacity, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 2),
            "append_doubled");
        auto* growCapacity = builder->CreateSelect(
            builder->CreateICmpUGT(needed, doubled, "append_need_double"),
            needed, doubled, "append_grow_capacity");
        auto* newBase = builder->CreateCall(
            module->getFunction("realloc"), {base, growCapacity},
            "append_realloc");
        emitAllocationCheck(newBase, "out of memory\n");
        builder->CreateStore(newBase, storage);
        builder->CreateStore(growCapacity, capacityPtr);
        builder->CreateCall(module->getFunction("strcat"),
                            {newBase, suffix});
        builder->CreateBr(doneBB);

        builder->SetInsertPoint(appendBB);
        builder->CreateCall(module->getFunction("strcat"), {base, suffix});
        builder->CreateBr(doneBB);

        builder->SetInsertPoint(doneBB);
    }

    llvm::AllocaInst* createEntryAlloca(llvm::Type* type,
                                        const std::string& name) {
        return createFunctionEntryAlloca(currentFunction, type, name);
    }

    llvm::AllocaInst* createFunctionEntryAlloca(llvm::Function* function,
                                                llvm::Type* type,
                                                const std::string& name) {
        llvm::BasicBlock& entry = function->getEntryBlock();
        llvm::IRBuilder<> entryBuilder(&entry, entry.begin());
        return entryBuilder.CreateAlloca(type, nullptr, name);
    }

    llvm::Constant* getEmptyString() {
        if (!emptyString)
            emptyString = builder->CreateGlobalString("", "empty_str");
        return emptyString;
    }

    llvm::Constant* getFormatString(const std::string& format) {
        auto found = formatCache.find(format);
        if (found != formatCache.end()) return found->second;
        auto* global = builder->CreateGlobalString(format, "fmt");
        formatCache[format] = global;
        return global;
    }

    llvm::Constant* getDefaultConstant(const TypeInfo& info) {
        llvm::Type* ty = llvmTypeFor(info);
        if (ty->isIntegerTy()) return llvm::ConstantInt::get(ty, 0);
        if (ty->isFloatingPointTy()) return llvm::ConstantFP::get(ty, 0.0);
        if (ty->isPointerTy()) return getEmptyString();
        if (ty->isArrayTy()) {
            if (info.elem && info.elem->kind == TypeInfo::Str) {
                std::vector<llvm::Constant*> values(info.count,
                                                    getEmptyString());
                return llvm::ConstantArray::get(
                    llvm::cast<llvm::ArrayType>(ty), values);
            }
            return llvm::ConstantAggregateZero::get(ty);
        }
        return llvm::Constant::getNullValue(ty);
    }

    bool getConstantString(llvm::Value* value, std::string& out) const {
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(value);
        if (!global || !global->isConstant()) return false;
        auto* data = llvm::dyn_cast<llvm::ConstantDataArray>(
            global->getInitializer());
        if (!data || !data->isCString()) return false;
        out = data->getAsCString().str();
        return true;
    }

    static bool containsVariable(const ASTNode* node, const std::string& name) {
        if (!node) return false;
        switch (node->type) {
            case NodeType::Program:
            case NodeType::Block: {
                const auto& statements =
                    node->type == NodeType::Program
                        ? static_cast<const Program*>(node)->statements
                        : static_cast<const Block*>(node)->statements;
                for (const auto& statement : statements)
                    if (containsVariable(statement.get(), name)) return true;
                return false;
            }
            case NodeType::FunctionDecl:
                return containsVariable(
                    static_cast<const FunctionDecl*>(node)->body.get(), name);
            case NodeType::ReturnStmt:
                return containsVariable(
                    static_cast<const ReturnStmt*>(node)->value.get(), name);
            case NodeType::VarDecl:
                return static_cast<const VarDecl*>(node)->name == name ||
                       containsVariable(
                           static_cast<const VarDecl*>(node)->init.get(), name);
            case NodeType::ConstDecl:
                return static_cast<const ConstDecl*>(node)->name == name ||
                       containsVariable(
                           static_cast<const ConstDecl*>(node)->init.get(), name);
            case NodeType::Assign: {
                auto* assign = static_cast<const Assign*>(node);
                return assign->name == name ||
                       containsVariable(assign->target.get(), name) ||
                       containsVariable(assign->value.get(), name);
            }
            case NodeType::PrintStmt: {
                for (const auto& argument :
                     static_cast<const PrintStmt*>(node)->args)
                    if (containsVariable(argument.get(), name)) return true;
                return false;
            }
            case NodeType::IfStmt: {
                auto* statement = static_cast<const IfStmt*>(node);
                return containsVariable(statement->condition.get(), name) ||
                       containsVariable(statement->thenBlock.get(), name) ||
                       containsVariable(statement->elseBlock.get(), name);
            }
            case NodeType::WhileStmt: {
                auto* statement = static_cast<const WhileStmt*>(node);
                return containsVariable(statement->condition.get(), name) ||
                       containsVariable(statement->body.get(), name);
            }
            case NodeType::Variable:
                return static_cast<const Variable*>(node)->name == name;
            case NodeType::UnaryOp:
                return containsVariable(
                    static_cast<const UnaryOp*>(node)->operand.get(), name);
            case NodeType::BinaryOp: {
                auto* binary = static_cast<const BinaryOp*>(node);
                return containsVariable(binary->left.get(), name) ||
                       containsVariable(binary->right.get(), name);
            }
            case NodeType::Call: {
                for (const auto& argument : static_cast<const Call*>(node)->args)
                    if (containsVariable(argument.get(), name)) return true;
                return false;
            }
            case NodeType::ArrayLiteral: {
                for (const auto& element :
                     static_cast<const ArrayLiteral*>(node)->elements)
                    if (containsVariable(element.get(), name)) return true;
                return false;
            }
            case NodeType::IndexExpr: {
                auto* index = static_cast<const IndexExpr*>(node);
                return containsVariable(index->base.get(), name) ||
                       containsVariable(index->index.get(), name);
            }
            default:
                return false;
        }
    }

    static void checkSafeUsage(const ASTNode* node, const std::string& name,
                               bool& safe) {
        if (!node || !safe) return;
        switch (node->type) {
            case NodeType::Program:
            case NodeType::Block: {
                const auto& statements =
                    node->type == NodeType::Program
                        ? static_cast<const Program*>(node)->statements
                        : static_cast<const Block*>(node)->statements;
                for (const auto& statement : statements)
                    checkSafeUsage(statement.get(), name, safe);
                return;
            }
            case NodeType::VarDecl: {
                auto* declaration = static_cast<const VarDecl*>(node);
                if (declaration->name == name) {
                    checkSafeUsage(declaration->init.get(), name, safe);
                } else if (containsVariable(declaration->init.get(), name)) {
                    safe = false;
                }
                return;
            }
            case NodeType::ConstDecl: {
                if (containsVariable(
                        static_cast<const ConstDecl*>(node)->init.get(), name))
                    safe = false;
                return;
            }
            case NodeType::Assign: {
                auto* assign = static_cast<const Assign*>(node);
                if (!assign->target && assign->name == name) {
                    checkSafeUsage(assign->value.get(), name, safe);
                } else {
                    if (containsVariable(assign->value.get(), name) ||
                        containsVariable(assign->target.get(), name))
                        safe = false;
                }
                return;
            }
            case NodeType::ReturnStmt:
                if (containsVariable(
                        static_cast<const ReturnStmt*>(node)->value.get(),
                        name))
                    safe = false;
                return;
            case NodeType::Call: {
                for (const auto& argument : static_cast<const Call*>(node)->args)
                    if (containsVariable(argument.get(), name)) safe = false;
                return;
            }
            case NodeType::ArrayLiteral: {
                for (const auto& element :
                     static_cast<const ArrayLiteral*>(node)->elements)
                    if (containsVariable(element.get(), name)) safe = false;
                return;
            }
            case NodeType::IfStmt: {
                auto* statement = static_cast<const IfStmt*>(node);
                checkSafeUsage(statement->condition.get(), name, safe);
                checkSafeUsage(statement->thenBlock.get(), name, safe);
                checkSafeUsage(statement->elseBlock.get(), name, safe);
                return;
            }
            case NodeType::WhileStmt: {
                auto* statement = static_cast<const WhileStmt*>(node);
                checkSafeUsage(statement->condition.get(), name, safe);
                checkSafeUsage(
                    statement->body.get(), name, safe);
                return;
            }
            case NodeType::PrintStmt: {
                for (const auto& argument :
                     static_cast<const PrintStmt*>(node)->args)
                    checkSafeUsage(argument.get(), name, safe);
                return;
            }
            case NodeType::BinaryOp: {
                auto* binary = static_cast<const BinaryOp*>(node);
                checkSafeUsage(binary->left.get(), name, safe);
                checkSafeUsage(binary->right.get(), name, safe);
                return;
            }
            case NodeType::UnaryOp:
                checkSafeUsage(
                    static_cast<const UnaryOp*>(node)->operand.get(), name, safe);
                return;
            case NodeType::IndexExpr: {
                auto* index = static_cast<const IndexExpr*>(node);
                checkSafeUsage(index->base.get(), name, safe);
                checkSafeUsage(index->index.get(), name, safe);
                return;
            }
            default:
                return;
        }
    }

    void computeAppendSafeVars(
        const std::vector<const ASTNode*>& roots,
        const std::vector<const FunctionDecl*>& excluded,
        std::set<std::string>& result) const {
        result.clear();
        std::map<std::string, int> declarationCounts;
        std::map<std::string, bool> candidate;
        std::function<void(const ASTNode*)> collect =
            [&](const ASTNode* node) {
                if (!node) return;
                if (node->type == NodeType::VarDecl) {
                    auto* declaration = static_cast<const VarDecl*>(node);
                    ++declarationCounts[declaration->name];
                    bool stringType =
                        declaration->type == "str" ||
                        (declaration->type.empty() && declaration->init &&
                         (declaration->init->type == NodeType::StringLit ||
                          declaration->init->type == NodeType::IndexExpr ||
                          declaration->init->type == NodeType::BinaryOp ||
                          (declaration->init->type == NodeType::Call &&
                           (static_cast<const Call*>(declaration->init.get())->name ==
                                "input" ||
                            static_cast<const Call*>(declaration->init.get())->name ==
                                "str"))));
                    candidate[declaration->name] = stringType;
                }
                if (node->type == NodeType::Program ||
                    node->type == NodeType::Block) {
                    const auto& statements =
                        node->type == NodeType::Program
                            ? static_cast<const Program*>(node)->statements
                            : static_cast<const Block*>(node)->statements;
                    for (const auto& statement : statements)
                        collect(statement.get());
                } else if (node->type == NodeType::FunctionDecl) {
                    collect(static_cast<const FunctionDecl*>(node)->body.get());
                } else if (node->type == NodeType::IfStmt) {
                    auto* statement = static_cast<const IfStmt*>(node);
                    collect(statement->thenBlock.get());
                    collect(statement->elseBlock.get());
                } else if (node->type == NodeType::WhileStmt) {
                    collect(static_cast<const WhileStmt*>(node)->body.get());
                }
            };
        for (const auto* root : roots) collect(root);

        for (const auto& entry : declarationCounts) {
            if (entry.second != 1) continue;
            const std::string& name = entry.first;
            if (!candidate[name]) continue;
            bool safe = true;
            for (const auto* root : roots)
                checkSafeUsage(root, name, safe);
            for (const auto* function : excluded) {
                if (containsVariable(function->body.get(), name)) {
                    safe = false;
                    break;
                }
            }
            if (safe) result.insert(name);
        }
    }

    void pruneUnusedDeclarations() {
        std::vector<llvm::Function*> deadFunctions;
        for (llvm::Function& function : module->functions()) {
            if (function.isDeclaration() && function.use_empty())
                deadFunctions.push_back(&function);
        }
        for (auto* function : deadFunctions) function->eraseFromParent();
        std::vector<llvm::GlobalVariable*> deadGlobals;
        for (llvm::GlobalVariable& global : module->globals()) {
            if (global.hasLocalLinkage() && global.use_empty())
                deadGlobals.push_back(&global);
        }
        for (auto* global : deadGlobals) global->eraseFromParent();
    }


    static bool isReachableFrom(llvm::BasicBlock* from, llvm::BasicBlock* target) {
        std::set<llvm::BasicBlock*> visited;
        std::vector<llvm::BasicBlock*> work;
        work.push_back(from);
        while (!work.empty()) {
            auto* bb = work.back();
            work.pop_back();
            if (!visited.insert(bb).second) continue;
            if (bb == target) return true;
            auto* term = bb->getTerminator();
            if (!term) continue;
            for (unsigned i = 0; i < term->getNumSuccessors(); ++i)
                work.push_back(term->getSuccessor(i));
        }
        return false;
    }

    llvm::PointerType* getInt8PtrTy() {
        return llvm::PointerType::get(context, 0);
    }

    llvm::Type* llvmTypeFor(const TypeInfo& type) {
        switch (type.kind) {
            case TypeInfo::Int:
                return llvm::Type::getIntNTy(context, type.bits);
            case TypeInfo::Float:
                if (type.bits == 16) return llvm::Type::getHalfTy(context);
                if (type.bits == 32) return llvm::Type::getFloatTy(context);
                if (type.bits == 128) return llvm::Type::getFP128Ty(context);
                return llvm::Type::getDoubleTy(context);
            case TypeInfo::Str:
                return getInt8PtrTy();
            case TypeInfo::Void:
                return llvm::Type::getVoidTy(context);
            case TypeInfo::Array:
                if (!type.elem) return llvm::Type::getInt32Ty(context);
                return llvm::ArrayType::get(llvmTypeFor(*type.elem), type.count);
            default:
                return llvm::Type::getInt32Ty(context);
        }
    }

    void addDefaultReturn(const TypeInfo& info) {
        llvm::Type* ty = llvmTypeFor(info);
        if (ty->isVoidTy()) {
            builder->CreateRetVoid();
        } else if (ty->isIntegerTy()) {
            builder->CreateRet(llvm::ConstantInt::get(ty, 0));
        } else if (ty->isFloatingPointTy()) {
            builder->CreateRet(llvm::ConstantFP::get(ty, 0.0));
        } else if (ty->isPointerTy()) {
            builder->CreateRet(getEmptyString());
        } else if (ty->isArrayTy()) {
            if (info.elem && info.elem->kind == TypeInfo::Str) {
                std::vector<llvm::Constant*> values(info.count,
                                                    getEmptyString());
                builder->CreateRet(llvm::ConstantArray::get(
                    llvm::cast<llvm::ArrayType>(ty), values));
            } else {
                builder->CreateRet(llvm::ConstantAggregateZero::get(ty));
            }
        } else {
            builder->CreateRetVoid();
        }
    }

    void storeDefaultValue(llvm::Value* storage, const TypeInfo& info) {
        llvm::Type* ty = llvmTypeFor(info);
        if (ty->isIntegerTy()) {
            builder->CreateStore(llvm::ConstantInt::get(ty, 0), storage);
        } else if (ty->isFloatingPointTy()) {
            builder->CreateStore(llvm::ConstantFP::get(ty, 0.0), storage);
        } else if (ty->isPointerTy()) {
            builder->CreateStore(getEmptyString(), storage);
        } else if (ty->isArrayTy()) {
            if (info.elem && info.elem->kind == TypeInfo::Str) {
                std::vector<llvm::Constant*> values(info.count,
                                                    getEmptyString());
                builder->CreateStore(llvm::ConstantArray::get(
                    llvm::cast<llvm::ArrayType>(ty), values), storage);
            } else {
                builder->CreateStore(
                    llvm::ConstantAggregateZero::get(ty), storage);
            }
        } else {
            error("cannot initialize a variable of this type");
        }
    }

    static std::string apIntToString(const llvm::APInt& value, bool isSigned) {
        llvm::SmallVector<char, 64> buffer;
        value.toString(buffer, 10, isSigned);
        return std::string(buffer.begin(), buffer.end());
    }

    static double apIntToDouble(const llvm::APInt& value, bool isSigned) {
        llvm::APFloat converted(llvm::APFloat::IEEEdouble());
        converted.convertFromAPInt(value, isSigned,
                                   llvm::APFloat::rmNearestTiesToEven);
        return converted.convertToDouble();
    }

    llvm::ConstantInt* convertConstantInt(const llvm::ConstantInt* constant,
                                          const TypeInfo& from,
                                          const TypeInfo& to, bool& ok) {
        ok = false;
        if (to.kind != TypeInfo::Int) return nullptr;
        llvm::APInt value = constant->getValue();
        unsigned width = value.getBitWidth();
        if (width < to.bits) width = to.bits;
        ++width;
        llvm::APInt extended = from.isUnsigned ? value.zext(width)
                                               : value.sext(width);
        llvm::APInt low;
        llvm::APInt high;
        if (to.isUnsigned) {
            low = llvm::APInt(width, 0);
            high = llvm::APInt::getMaxValue(to.bits).zext(width);
        } else {
            low = llvm::APInt::getSignedMinValue(to.bits).sext(width);
            high = llvm::APInt::getSignedMaxValue(to.bits).sext(width);
        }
        bool fits = extended.sge(low) && extended.sle(high);
        if (!fits) return nullptr;
        ok = true;
        return llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(
            llvm::Type::getIntNTy(context, to.bits),
            extended.trunc(to.bits)));
    }

    llvm::Value* convertTyped(llvm::Value* value, const TypeInfo& from,
                              const TypeInfo& to, bool explicitConversion,
                              const std::string& where) {
        if (!value) return nullptr;
        if (from == to) return value;
        std::string prefix = where.empty() ? std::string() : where + ": ";

        if (from.kind == TypeInfo::Invalid || to.kind == TypeInfo::Invalid)
            return nullptr;

        if (from.kind == TypeInfo::Array || to.kind == TypeInfo::Array) {
            error(prefix + "array values cannot be converted");
            return nullptr;
        }
        if (from.kind == TypeInfo::Void || to.kind == TypeInfo::Void) {
            error(prefix + "cannot convert '" + from.name() + "' to '" +
                  to.name() + "'");
            return nullptr;
        }
        if (from.kind == TypeInfo::Str || to.kind == TypeInfo::Str) {
            if (from.kind == TypeInfo::Str && to.kind == TypeInfo::Str)
                return value;
            error(prefix + "cannot convert '" + from.name() + "' to '" +
                  to.name() + "'");
            return nullptr;
        }

        if (from.kind == TypeInfo::Int && to.kind == TypeInfo::Int) {
            if (!explicitConversion) {
                if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
                    bool ok = false;
                    auto* converted = convertConstantInt(constant, from, to, ok);
                    if (ok) return converted;
                    error(prefix + "constant " +
                          apIntToString(constant->getValue(), !from.isUnsigned) +
                          " does not fit in type '" + to.name() + "'");
                    return nullptr;
                }
                if (from.isUnsigned != to.isUnsigned) {
                    error(prefix + "cannot implicitly convert '" + from.name() +
                          "' to '" + to.name() +
                          "' because it changes signedness; use int() or uint()");
                    return nullptr;
                }
                if (to.bits < from.bits) {
                    error(prefix + "narrowing from '" + from.name() + "' to '" +
                          to.name() + "' requires an explicit conversion");
                    return nullptr;
                }
            }
            llvm::Type* targetTy = llvm::Type::getIntNTy(context, to.bits);
            if (to.bits > from.bits)
                return from.isUnsigned ? builder->CreateZExt(value, targetTy)
                                       : builder->CreateSExt(value, targetTy);
            if (to.bits < from.bits)
                return builder->CreateTrunc(value, targetTy);
            return value;
        }

        if (from.kind == TypeInfo::Int && to.kind == TypeInfo::Float) {
            llvm::Type* targetTy = llvmTypeFor(to);
            return from.isUnsigned ? builder->CreateUIToFP(value, targetTy)
                                   : builder->CreateSIToFP(value, targetTy);
        }

        if (from.kind == TypeInfo::Float && to.kind == TypeInfo::Int) {
            if (!explicitConversion) {
                error(prefix + "converting '" + from.name() + "' to '" +
                      to.name() + "' requires int() or uint()");
                return nullptr;
            }
            llvm::Type* targetTy = llvmTypeFor(to);
            llvm::Function* saturating = llvm::Intrinsic::getDeclaration(
                module.get(),
                to.isUnsigned ? llvm::Intrinsic::fptoui_sat
                              : llvm::Intrinsic::fptosi_sat,
                {targetTy, value->getType()});
            return builder->CreateCall(saturating, {value}, "fp_to_int");
        }

        if (from.kind == TypeInfo::Float && to.kind == TypeInfo::Float) {
            llvm::Type* targetTy = llvmTypeFor(to);
            if (to.bits > from.bits)
                return builder->CreateFPExt(value, targetTy);
            if (to.bits < from.bits)
                return builder->CreateFPTrunc(value, targetTy);
            return value;
        }

        error(prefix + "cannot convert '" + from.name() + "' to '" +
              to.name() + "'");
        return nullptr;
    }

    llvm::Constant* convertConstantTyped(llvm::Constant* constant,
                                         const TypeInfo& from,
                                         const TypeInfo& to,
                                         const std::string& name) {
        if (from == to) return constant;
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(constant)) {
            if (to.kind == TypeInfo::Int) {
                bool ok = false;
                auto* converted = convertConstantInt(ci, from, to, ok);
                if (ok) return converted;
                error("constant '" + name + "' value " +
                      apIntToString(ci->getValue(), !from.isUnsigned) +
                      " does not fit in type '" + to.name() + "'");
                return nullptr;
            }
            if (to.kind == TypeInfo::Float) {
                double number =
                    apIntToDouble(ci->getValue(), !from.isUnsigned);
                return llvm::ConstantFP::get(llvmTypeFor(to), number);
            }
        }
        if (auto* cf = llvm::dyn_cast<llvm::ConstantFP>(constant)) {
            if (to.kind == TypeInfo::Float)
                return llvm::ConstantFP::get(llvmTypeFor(to),
                    cf->getValueAPF().convertToDouble());
            if (to.kind == TypeInfo::Int) {
                error("constant '" + name + "' of type '" + from.name() +
                      "' requires an explicit conversion to '" + to.name() +
                      "' with int() or uint()");
                return nullptr;
            }
        }
        error("constant '" + name + "' has an incompatible declared type");
        return nullptr;
    }

    bool mergeNumericTypes(TypeInfo& leftType, TypeInfo& rightType,
                           llvm::Value*& leftValue, llvm::Value*& rightValue,
                           TypeInfo& result, std::string& error) {
        if (leftType.kind == TypeInfo::Str || rightType.kind == TypeInfo::Str) {
            if (leftType.kind == TypeInfo::Str &&
                rightType.kind == TypeInfo::Str) {
                result = TypeInfo::strType();
                return true;
            }
            error = "cannot mix a string with a number";
            return false;
        }
        if (leftType.kind == TypeInfo::Float ||
            rightType.kind == TypeInfo::Float) {
            if (leftType.kind == TypeInfo::Float &&
                rightType.kind == TypeInfo::Float) {
                result = TypeInfo::floatType(
                    leftType.bits > rightType.bits ? leftType.bits
                                                   : rightType.bits);
                return true;
            }
            if (leftType.kind == TypeInfo::Int && rightType.kind == TypeInfo::Float) {
                result = TypeInfo::floatType(64);
                return true;
            }
            if (leftType.kind == TypeInfo::Float && rightType.kind == TypeInfo::Int) {
                result = TypeInfo::floatType(64);
                return true;
            }
            error = "cannot mix a number with a string";
            return false;
        }

        if (leftType.kind != TypeInfo::Int || rightType.kind != TypeInfo::Int) {
            error = "operator requires numeric operands";
            return false;
        }

        std::string adaptationHint;
        auto adaptConstant = [&](TypeInfo& from, TypeInfo& to,
                                 llvm::Value*& value) -> bool {
            auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
            if (!constant || to.kind != TypeInfo::Int) return false;
            bool ok = false;
            auto* converted = convertConstantInt(constant, from, to, ok);
            if (!ok) {
                if (adaptationHint.empty())
                    adaptationHint = "constant " +
                        apIntToString(constant->getValue(), !from.isUnsigned) +
                        " does not fit in '" + to.name() + "'";
                return false;
            }
            value = converted;
            from = to;
            return true;
        };

        bool leftConstant = llvm::isa<llvm::ConstantInt>(leftValue);
        bool rightConstant = llvm::isa<llvm::ConstantInt>(rightValue);
        if (leftConstant && !rightConstant) {
            adaptConstant(leftType, rightType, leftValue);
        } else if (rightConstant && !leftConstant) {
            adaptConstant(rightType, leftType, rightValue);
        } else if (leftConstant && rightConstant && leftType != rightType) {
            if (!adaptConstant(leftType, rightType, leftValue))
                adaptConstant(rightType, leftType, rightValue);
        }

        if (leftType.isUnsigned != rightType.isUnsigned) {
            const std::string& signedName =
                leftType.isUnsigned ? rightType.name() : leftType.name();
            const std::string& unsignedName =
                leftType.isUnsigned ? leftType.name() : rightType.name();
            error = "cannot mix signed '" + signedName + "' with unsigned '" +
                    unsignedName +
                    "'; convert one operand explicitly with int() or uint()";
            if (!adaptationHint.empty())
                error += " (" + adaptationHint + ")";
            return false;
        }

        result = TypeInfo::intType(
            leftType.bits > rightType.bits ? leftType.bits : rightType.bits,
            leftType.isUnsigned);
        return true;
    }

    llvm::Value* toBool(llvm::Value* v) {
        if (!v) return nullptr;
        llvm::Type* ty = v->getType();
        if (ty->isIntegerTy())
            return builder->CreateICmpNE(
                v, llvm::ConstantInt::get(ty, 0), "cond");
        if (ty->isFloatingPointTy())
            return builder->CreateFCmpUNE(
                v, llvm::ConstantFP::get(ty, 0.0), "fcond");
        if (ty->isPointerTy())
            return builder->CreateICmpNE(
                builder->CreateCall(module->getFunction("strlen"), {v}, "strlen"),
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0), "scond");
        error("condition must be a number or a string");
        return nullptr;
    }

    llvm::Value* emitCheckedDivision(llvm::Value* left, llvm::Value* right,
                                     const TypeInfo& type) {
        auto* rightConstant = llvm::dyn_cast<llvm::ConstantInt>(right);
        auto* leftConstant = llvm::dyn_cast<llvm::ConstantInt>(left);
        if (rightConstant && rightConstant->isZero()) {
            error("division by zero");
            return nullptr;
        }
        bool signedType = !type.isUnsigned;
        if (signedType && rightConstant && rightConstant->isMinusOne() &&
            leftConstant &&
            leftConstant->getValue() ==
                llvm::APInt::getSignedMinValue(type.bits)) {
            error("integer division overflow");
            return nullptr;
        }

        bool needZeroCheck = !rightConstant;
        bool needOverflowCheck =
            signedType && (rightConstant ? rightConstant->isMinusOne() : true);
        if (!needZeroCheck && !needOverflowCheck) {
            return signedType ? builder->CreateSDiv(left, right, "divtmp")
                              : builder->CreateUDiv(left, right, "divtmp");
        }

        llvm::Type* intTy = right->getType();
        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(
            context, "div_ok", currentFunction);
        if (needZeroCheck) {
            llvm::BasicBlock* zeroBB = llvm::BasicBlock::Create(
                context, "div_zero", currentFunction);
            llvm::BasicBlock* nextBB = needOverflowCheck
                ? llvm::BasicBlock::Create(context, "div_check", currentFunction)
                : okBB;
            auto* isZero = builder->CreateICmpEQ(
                right, llvm::ConstantInt::get(intTy, 0), "div_is_zero");
            builder->CreateCondBr(isZero, zeroBB, nextBB);
            builder->SetInsertPoint(zeroBB);
            emitRuntimeError("division by zero\n");
            if (needOverflowCheck) builder->SetInsertPoint(nextBB);
        }
        if (needOverflowCheck) {
            llvm::BasicBlock* overflowBB = llvm::BasicBlock::Create(
                context, "div_overflow", currentFunction);
            auto* isMin = builder->CreateICmpEQ(
                left, llvm::ConstantInt::get(
                          intTy, llvm::APInt::getSignedMinValue(type.bits)),
                "div_is_min");
            auto* isMinusOne = builder->CreateICmpEQ(
                right, llvm::ConstantInt::get(
                           intTy, llvm::APInt::getAllOnes(type.bits)),
                "div_is_minus_one");
            auto* overflow = builder->CreateAnd(isMin, isMinusOne,
                                                "div_overflow_value");
            builder->CreateCondBr(overflow, overflowBB, okBB);
            builder->SetInsertPoint(overflowBB);
            emitRuntimeError("integer division overflow\n");
        }
        builder->SetInsertPoint(okBB);
        return signedType ? builder->CreateSDiv(left, right, "divtmp")
                          : builder->CreateUDiv(left, right, "divtmp");
    }

    void declarePrintf() {
        std::vector<llvm::Type*> args = {getInt8PtrTy()};
        llvm::FunctionType* fnType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context), args, true);
        module->getOrInsertFunction("printf", fnType);
    }

    void declareStringFunctions() {
        std::vector<llvm::Type*> mallocArgs = {llvm::Type::getInt64Ty(context)};
        llvm::FunctionType* mallocType = llvm::FunctionType::get(
            getInt8PtrTy(), mallocArgs, false);
        module->getOrInsertFunction("malloc", mallocType);
        llvm::FunctionType* freeType = llvm::FunctionType::get(
            llvm::Type::getVoidTy(context), {getInt8PtrTy()}, false);
        module->getOrInsertFunction("free", freeType);

        std::vector<llvm::Type*> strcpyArgs = {getInt8PtrTy(), getInt8PtrTy()};
        llvm::FunctionType* strcpyType = llvm::FunctionType::get(
            getInt8PtrTy(), strcpyArgs, false);
        module->getOrInsertFunction("strcpy", strcpyType);

        std::vector<llvm::Type*> strcatArgs = {getInt8PtrTy(), getInt8PtrTy()};
        llvm::FunctionType* strcatType = llvm::FunctionType::get(
            getInt8PtrTy(), strcatArgs, false);
        module->getOrInsertFunction("strcat", strcatType);

        std::vector<llvm::Type*> strlenArgs = {getInt8PtrTy()};
        llvm::FunctionType* strlenType = llvm::FunctionType::get(
            llvm::Type::getInt64Ty(context), strlenArgs, false);
        module->getOrInsertFunction("strlen", strlenType);

        std::vector<llvm::Type*> reallocArgs = {
            getInt8PtrTy(), llvm::Type::getInt64Ty(context)
        };
        llvm::FunctionType* reallocType = llvm::FunctionType::get(
            getInt8PtrTy(), reallocArgs, false);
        module->getOrInsertFunction("realloc", reallocType);

        std::vector<llvm::Type*> snprintfArgs = {
            getInt8PtrTy(), llvm::Type::getInt64Ty(context), getInt8PtrTy()
        };
        llvm::FunctionType* snprintfType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context), snprintfArgs, true);
        module->getOrInsertFunction("snprintf", snprintfType);

        std::vector<llvm::Type*> getcharArgs = {};
        llvm::FunctionType* getcharType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context), getcharArgs, false);
        module->getOrInsertFunction("getchar", getcharType);

        std::vector<llvm::Type*> atofArgs = {getInt8PtrTy()};
        llvm::FunctionType* atofType = llvm::FunctionType::get(
            llvm::Type::getDoubleTy(context), atofArgs, false);
        module->getOrInsertFunction("atof", atofType);
    }

    void declareRuntimeFunctions() {
        llvm::FunctionType* writeType = llvm::FunctionType::get(
            llvm::Type::getInt64Ty(context),
            {llvm::Type::getInt32Ty(context), getInt8PtrTy(),
             llvm::Type::getInt64Ty(context)},
            false);
        module->getOrInsertFunction("write", writeType);

        llvm::FunctionType* exitType = llvm::FunctionType::get(
            llvm::Type::getVoidTy(context),
            {llvm::Type::getInt32Ty(context)}, false);
        module->getOrInsertFunction("exit", exitType);
    }

    void declareQuadMathFunctions() {
        if (quadMathDeclared) return;
        quadMathDeclared = true;
        llvm::FunctionType* snprintfType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context),
            {getInt8PtrTy(), llvm::Type::getInt64Ty(context), getInt8PtrTy()},
            true);
        module->getOrInsertFunction("quadmath_snprintf", snprintfType);

        llvm::FunctionType* strtoType = llvm::FunctionType::get(
            llvm::Type::getFP128Ty(context),
            {getInt8PtrTy(), getInt8PtrTy()}, false);
        module->getOrInsertFunction("strtoflt128", strtoType);
    }

    void emitRuntimeError(const std::string& message) {
        auto* text = getFormatString(message);
        builder->CreateCall(module->getFunction("write"), {
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 2),
            text,
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                   static_cast<uint64_t>(message.size()))
        });
        builder->CreateCall(module->getFunction("exit"), {
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)
        });
        builder->CreateUnreachable();
    }

    llvm::Value* emitBoundsCheckedIndex(llvm::Value* index,
                                        llvm::Value* length,
                                        bool signedIndex,
                                        const char* kind) {
        unsigned indexBits = index->getType()->getIntegerBitWidth();
        unsigned workBits = indexBits < 64 ? 64 : indexBits;
        llvm::Type* workTy = llvm::Type::getIntNTy(context, workBits);
        if (indexBits < workBits) {
            index = signedIndex ? builder->CreateSExt(index, workTy, "idx_sext")
                                : builder->CreateZExt(index, workTy, "idx_zext");
        }
        if (length->getType() != workTy)
            length = builder->CreateZExt(length, workTy, "len_ext");

        llvm::Value* inRange = nullptr;
        if (signedIndex) {
            auto* nonNegative = builder->CreateICmpSGE(
                index, llvm::ConstantInt::get(workTy, 0), "idx_nonneg");
            auto* belowLength = builder->CreateICmpSLT(
                index, length, "idx_below_len");
            inRange = builder->CreateAnd(nonNegative, belowLength,
                                         "idx_in_range");
        } else {
            inRange = builder->CreateICmpULT(index, length, "idx_in_range");
        }

        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(
            context, "index_ok", currentFunction);
        llvm::BasicBlock* errorBB = llvm::BasicBlock::Create(
            context, "index_error", currentFunction);
        builder->CreateCondBr(inRange, okBB, errorBB);
        builder->SetInsertPoint(errorBB);
        emitRuntimeError(std::string(kind) + " index out of range\n");
        builder->SetInsertPoint(okBB);
        return index;
    }

    void emitAllocationCheck(llvm::Value* pointer, const std::string& message) {
        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(
            context, "alloc_ok", currentFunction);
        llvm::BasicBlock* failBB = llvm::BasicBlock::Create(
            context, "alloc_fail", currentFunction);
        auto* isNull = builder->CreateICmpEQ(
            pointer, llvm::ConstantPointerNull::get(getInt8PtrTy()),
            "alloc_is_null");
        builder->CreateCondBr(isNull, failBB, okBB);
        builder->SetInsertPoint(failBB);
        emitRuntimeError(message);
        builder->SetInsertPoint(okBB);
    }

    llvm::Function* integerToStringFunction(const TypeInfo& type) {
        std::string name = std::string("__vn_itoa_") +
                           (type.isUnsigned ? "u" : "i") +
                           std::to_string(type.bits);
        if (auto* existing = module->getFunction(name)) return existing;

        auto savedIP = builder->saveIP();
        auto* i8Ty = llvm::Type::getInt8Ty(context);
        auto* i32Ty = llvm::Type::getInt32Ty(context);
        auto* i64Ty = llvm::Type::getInt64Ty(context);
        unsigned workBits = type.bits < 8 ? 8 : type.bits;
        if (!type.isUnsigned) ++workBits;
        auto* workTy = llvm::Type::getIntNTy(context, workBits);
        auto* valueTy = llvm::Type::getIntNTy(context, type.bits);
        auto* fn = llvm::Function::Create(
            llvm::FunctionType::get(getInt8PtrTy(), {valueTy}, false),
            llvm::Function::PrivateLinkage, name, module.get());

        auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
        auto* loopBB = llvm::BasicBlock::Create(context, "digits", fn);
        auto* doneBB = llvm::BasicBlock::Create(context, "done", fn);
        auto* copyHead = llvm::BasicBlock::Create(context, "copy_head", fn);
        auto* copyBody = llvm::BasicBlock::Create(context, "copy_body", fn);
        auto* finishBB = llvm::BasicBlock::Create(context, "finish", fn);
        builder->SetInsertPoint(entry);

        llvm::Argument* argument = fn->arg_begin();
        llvm::Value* negative = nullptr;
        llvm::Value* magnitude = nullptr;
        if (type.isUnsigned) {
            negative = llvm::ConstantInt::getFalse(context);
            magnitude = builder->CreateZExt(argument, workTy, "mag");
        } else {
            auto* extended = builder->CreateSExt(argument, workTy, "signed");
            negative = builder->CreateICmpSLT(
                extended, llvm::ConstantInt::get(workTy, 0), "neg");
            auto* negated = builder->CreateNeg(extended, "neg_mag");
            magnitude = builder->CreateSelect(
                negative, negated, extended, "mag");
        }

        unsigned maxDigits = type.bits / 3 + 3;
        auto* bufferTy = llvm::ArrayType::get(i8Ty, maxDigits);
        auto* digits = createFunctionEntryAlloca(fn, bufferTy, "digits");
        auto* magSlot = createFunctionEntryAlloca(fn, workTy, "mag_slot");
        auto* idxSlot = createFunctionEntryAlloca(fn, i64Ty, "idx_slot");
        builder->CreateStore(magnitude, magSlot);
        builder->CreateStore(llvm::ConstantInt::get(i64Ty, 0), idxSlot);
        builder->CreateBr(loopBB);

        builder->SetInsertPoint(loopBB);
        auto* mag = builder->CreateLoad(workTy, magSlot, "mag_val");
        auto* idx = builder->CreateLoad(i64Ty, idxSlot, "idx_val");
        auto* ten = llvm::ConstantInt::get(workTy, 10);
        auto* digit = builder->CreateURem(mag, ten, "digit");
        auto* digit8 = builder->CreateTrunc(digit, i8Ty, "digit8");
        auto* ch = builder->CreateAdd(
            digit8, llvm::ConstantInt::get(i8Ty, '0'), "digit_ch");
        auto* slot = builder->CreateInBoundsGEP(
            bufferTy, digits,
            {llvm::ConstantInt::get(i32Ty, 0), idx}, "digit_slot");
        builder->CreateStore(ch, slot);
        auto* next = builder->CreateUDiv(mag, ten, "mag_next");
        builder->CreateStore(next, magSlot);
        auto* idxNext = builder->CreateAdd(
            idx, llvm::ConstantInt::get(i64Ty, 1), "idx_next");
        builder->CreateStore(idxNext, idxSlot);
        auto* zero = builder->CreateICmpEQ(
            next, llvm::ConstantInt::get(workTy, 0), "mag_zero");
        builder->CreateCondBr(zero, doneBB, loopBB);

        builder->SetInsertPoint(doneBB);
        auto* finalIdx = builder->CreateLoad(i64Ty, idxSlot, "idx_final");
        auto* negative64 = builder->CreateZExt(negative, i64Ty, "neg64");
        auto* total = builder->CreateAdd(finalIdx, negative64, "total_len");
        auto* allocSize = builder->CreateAdd(
            total, llvm::ConstantInt::get(i64Ty, 1), "alloc_size");
        auto* mallocFn = module->getFunction("malloc");
        auto* buffer = builder->CreateCall(mallocFn, {allocSize}, "itoa_buf");
        builder->CreateStore(
            llvm::ConstantInt::get(i8Ty, '-'),
            builder->CreateInBoundsGEP(
                i8Ty, buffer, llvm::ConstantInt::get(i64Ty, 0), "buf0"));
        auto* offset = builder->CreateZExt(negative, i64Ty, "offset");
        auto* outStart = builder->CreateInBoundsGEP(i8Ty, buffer, offset, "out_start");
        auto* outSlot =
            createFunctionEntryAlloca(fn, getInt8PtrTy(), "out_slot");
        builder->CreateStore(outStart, outSlot);
        auto* jSlot = createFunctionEntryAlloca(fn, i64Ty, "j_slot");
        builder->CreateStore(finalIdx, jSlot);
        builder->CreateBr(copyHead);

        builder->SetInsertPoint(copyHead);
        auto* j = builder->CreateLoad(i64Ty, jSlot, "j");
        auto* jZero = builder->CreateICmpEQ(
            j, llvm::ConstantInt::get(i64Ty, 0), "j_zero");
        builder->CreateCondBr(jZero, finishBB, copyBody);

        builder->SetInsertPoint(copyBody);
        auto* jPrev = builder->CreateSub(
            j, llvm::ConstantInt::get(i64Ty, 1), "j_prev");
        builder->CreateStore(jPrev, jSlot);
        auto* source = builder->CreateInBoundsGEP(
            bufferTy, digits,
            {llvm::ConstantInt::get(i32Ty, 0), jPrev}, "src");
        auto* sourceChar = builder->CreateLoad(i8Ty, source, "src_ch");
        auto* outPtr = builder->CreateLoad(getInt8PtrTy(), outSlot, "out_ptr");
        builder->CreateStore(sourceChar, outPtr);
        auto* outNext = builder->CreateInBoundsGEP(
            i8Ty, outPtr, llvm::ConstantInt::get(i64Ty, 1), "out_next");
        builder->CreateStore(outNext, outSlot);
        builder->CreateBr(copyHead);

        builder->SetInsertPoint(finishBB);
        auto* endPtr = builder->CreateLoad(getInt8PtrTy(), outSlot, "end_ptr");
        builder->CreateStore(llvm::ConstantInt::get(i8Ty, 0), endPtr);
        builder->CreateRet(buffer);

        builder->restoreIP(savedIP);
        return fn;
    }

    llvm::Function* integerFromStringFunction(const TypeInfo& type) {
        std::string name = std::string("__vn_atoi_") +
                           (type.isUnsigned ? "u" : "i") +
                           std::to_string(type.bits);
        if (auto* existing = module->getFunction(name)) return existing;

        auto savedIP = builder->saveIP();
        auto* i8Ty = llvm::Type::getInt8Ty(context);
        auto* i64Ty = llvm::Type::getInt64Ty(context);
        auto* valueTy = llvm::Type::getIntNTy(context, type.bits);
        auto* fn = llvm::Function::Create(
            llvm::FunctionType::get(valueTy, {getInt8PtrTy()}, false),
            llvm::Function::PrivateLinkage, name, module.get());

        auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
        auto* skipBB = llvm::BasicBlock::Create(context, "skip_space", fn);
        auto* skipBodyBB = llvm::BasicBlock::Create(context, "skip_body", fn);
        auto* signBB = llvm::BasicBlock::Create(context, "sign", fn);
        auto* loopBB = llvm::BasicBlock::Create(context, "digits", fn);
        auto* bodyBB = llvm::BasicBlock::Create(context, "digit", fn);
        auto* doneBB = llvm::BasicBlock::Create(context, "done", fn);
        builder->SetInsertPoint(entry);

        llvm::Argument* argument = fn->arg_begin();
        auto* indexSlot = createFunctionEntryAlloca(fn, i64Ty, "index_slot");
        auto* valueSlot =
            createFunctionEntryAlloca(fn, valueTy, "value_slot");
        auto* negativeSlot = createFunctionEntryAlloca(
            fn, llvm::Type::getInt1Ty(context), "negative_slot");
        builder->CreateStore(llvm::ConstantInt::get(i64Ty, 0), indexSlot);
        builder->CreateStore(llvm::ConstantInt::get(valueTy, 0), valueSlot);
        builder->CreateStore(llvm::ConstantInt::getFalse(context), negativeSlot);
        builder->CreateBr(skipBB);

        builder->SetInsertPoint(skipBB);
        auto* skipIndex = builder->CreateLoad(i64Ty, indexSlot, "skip_index");
        auto* skipPtr = builder->CreateInBoundsGEP(
            i8Ty, argument, skipIndex, "skip_ptr");
        auto* skipChar = builder->CreateLoad(i8Ty, skipPtr, "skip_char");
        llvm::Value* isSpace = llvm::ConstantInt::getFalse(context);
        for (char spaceChar : {' ', '\t', '\n', '\r', '\v', '\f'}) {
            isSpace = builder->CreateOr(
                isSpace,
                builder->CreateICmpEQ(
                    skipChar, llvm::ConstantInt::get(i8Ty, spaceChar)),
                "is_space");
        }
        builder->CreateCondBr(isSpace, skipBodyBB, signBB);

        builder->SetInsertPoint(skipBodyBB);
        builder->CreateStore(
            builder->CreateAdd(skipIndex, llvm::ConstantInt::get(i64Ty, 1)),
            indexSlot);
        builder->CreateBr(skipBB);

        builder->SetInsertPoint(signBB);
        auto* signIndex = builder->CreateLoad(i64Ty, indexSlot, "sign_index");
        auto* signPtr = builder->CreateInBoundsGEP(
            i8Ty, argument, signIndex, "sign_ptr");
        auto* signChar = builder->CreateLoad(i8Ty, signPtr, "sign_char");
        auto* isPlus = builder->CreateICmpEQ(
            signChar, llvm::ConstantInt::get(i8Ty, '+'), "is_plus");
        auto* isMinus = builder->CreateICmpEQ(
            signChar, llvm::ConstantInt::get(i8Ty, '-'), "is_minus");
        auto* hasSign = builder->CreateOr(isPlus, isMinus, "has_sign");
        auto* signAdvance = builder->CreateSelect(
            hasSign, llvm::ConstantInt::get(i64Ty, 1),
            llvm::ConstantInt::get(i64Ty, 0), "sign_advance");
        builder->CreateStore(
            builder->CreateAdd(signIndex, signAdvance), indexSlot);
        builder->CreateStore(isMinus, negativeSlot);
        builder->CreateBr(loopBB);

        builder->SetInsertPoint(loopBB);
        auto* index = builder->CreateLoad(i64Ty, indexSlot, "index");
        auto* charPtr = builder->CreateInBoundsGEP(
            i8Ty, argument, index, "char_ptr");
        auto* ch = builder->CreateLoad(i8Ty, charPtr, "char");
        auto* atLeastZero = builder->CreateICmpUGE(
            ch, llvm::ConstantInt::get(i8Ty, '0'), "digit_low");
        auto* atMostNine = builder->CreateICmpULE(
            ch, llvm::ConstantInt::get(i8Ty, '9'), "digit_high");
        auto* isDigit = builder->CreateAnd(atLeastZero, atMostNine, "is_digit");
        builder->CreateCondBr(isDigit, bodyBB, doneBB);

        builder->SetInsertPoint(bodyBB);
        auto* value = builder->CreateLoad(valueTy, valueSlot, "value");
        auto* digit = builder->CreateSub(
            builder->CreateZExt(ch, valueTy), 
            llvm::ConstantInt::get(valueTy, '0'), "digit");
        auto* scaled = builder->CreateMul(
            value, llvm::ConstantInt::get(valueTy, 10), "scaled");
        auto* next = builder->CreateAdd(scaled, digit, "next");
        builder->CreateStore(next, valueSlot);
        builder->CreateStore(
            builder->CreateAdd(index, llvm::ConstantInt::get(i64Ty, 1)),
            indexSlot);
        builder->CreateBr(loopBB);

        builder->SetInsertPoint(doneBB);
        auto* result = builder->CreateLoad(valueTy, valueSlot, "result");
        auto* wasNegative = builder->CreateLoad(
            llvm::Type::getInt1Ty(context), negativeSlot, "was_negative");
        auto* negated = builder->CreateNeg(result, "negated");
        auto* finalValue = builder->CreateSelect(
            wasNegative, negated, result, "final");
        builder->CreateRet(finalValue);

        builder->restoreIP(savedIP);
        return fn;
    }

    llvm::Value* compileStr(llvm::Value* value, const TypeInfo& type) {
        if (!value) return nullptr;
        if (type.kind == TypeInfo::Str) return value;

        if (type.kind == TypeInfo::Int && type.bits > 64) {
            auto* fn = integerToStringFunction(type);
            return builder->CreateCall(fn, {value}, "int_str");
        }

        bool quad = type.kind == TypeInfo::Float && type.bits == 128;
        unsigned bufferSize = quad ? 5120 : 64;
        llvm::Type* bufType = llvm::ArrayType::get(
            llvm::Type::getInt8Ty(context), bufferSize);
        auto bufAlloca = createEntryAlloca(bufType, "str_buf");
        auto bufPtr = builder->CreatePointerCast(bufAlloca, getInt8PtrTy());

        std::string formatStr;
        if (type.kind == TypeInfo::Int) {
            formatStr = type.isUnsigned ? "%llu" : "%lld";
            if (type.bits < 64) {
                value = type.isUnsigned
                    ? builder->CreateZExt(value, llvm::Type::getInt64Ty(context))
                    : builder->CreateSExt(value, llvm::Type::getInt64Ty(context));
            }
        } else if (type.kind == TypeInfo::Float) {
            if (type.bits == 128) {
                declareQuadMathFunctions();
                formatStr = "%Qg";
            } else {
                formatStr = "%g";
            }
            if (type.bits == 16 || type.bits == 32)
                value = builder->CreateFPExt(value, llvm::Type::getDoubleTy(context));
        } else {
            error("str() cannot convert this value");
            return nullptr;
        }
        auto formatG = getFormatString(formatStr);

        if (quad) {
            builder->CreateCall(module->getFunction("quadmath_snprintf"), {
                bufPtr,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                       bufferSize),
                formatG,
                value
            });
        } else {
            builder->CreateCall(module->getFunction("snprintf"), {
                bufPtr,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                       bufferSize),
                formatG,
                value
            });
        }

        auto strlenFn = module->getFunction("strlen");
        auto actualLen = builder->CreateCall(strlenFn, {bufPtr});
        auto plusOne = builder->CreateAdd(actualLen,
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));

        auto mallocFn = module->getFunction("malloc");
        auto result = builder->CreateCall(mallocFn, {plusOne}, "str_result");
        auto strcpyFn = module->getFunction("strcpy");
        builder->CreateCall(strcpyFn, {result, bufPtr});
        return result;
    }

    unsigned conversionWidth(const Call* call, unsigned defaultWidth) {
        if (call->args.size() < 2) return defaultWidth;
        auto* number = static_cast<const Number*>(call->args[1].get());
        if (!number) return defaultWidth;
        return static_cast<unsigned>(std::stoul(number->value));
    }

    llvm::Value* compileIntegerConversion(const Call* call, bool unsignedTarget) {
        if (call->args.empty() || call->args.size() > 2) {
            error(std::string(unsignedTarget ? "uint" : "int") +
                  "() expects one argument and an optional width");
            return nullptr;
        }
        unsigned bits = conversionWidth(call, 32);
        TypeInfo target = TypeInfo::intType(bits, unsignedTarget);
        ExprResult argument = compileExpr(call->args[0].get());
        if (!argument.value) return nullptr;
        auto* arg = argument.value;
        TypeInfo from = argument.type;

        if (from.kind == TypeInfo::Str) {
            auto* fn = integerFromStringFunction(target);
            return builder->CreateCall(fn, {arg}, "parsed_int");
        }

        if (from.kind == TypeInfo::Int || from.kind == TypeInfo::Float)
            return convertTyped(arg, from, target, true, "conversion");

        error(std::string(unsignedTarget ? "uint" : "int") +
              "() cannot convert this value");
        return nullptr;
    }

    llvm::Value* compileFloat(const Call* call) {
        if (call->args.empty() || call->args.size() > 2) {
            error("float() expects one argument and an optional width");
            return nullptr;
        }
        unsigned bits = conversionWidth(call, 64);
        TypeInfo target = TypeInfo::floatType(bits);
        ExprResult argument = compileExpr(call->args[0].get());
        if (!argument.value) return nullptr;
        auto* arg = argument.value;
        TypeInfo from = argument.type;

        if (from.kind == TypeInfo::Str) {
            if (target.bits == 128) {
                declareQuadMathFunctions();
                return builder->CreateCall(
                    module->getFunction("strtoflt128"),
                    {arg, llvm::ConstantPointerNull::get(getInt8PtrTy())},
                    "parsed_quad");
            }
            auto* atofFn = module->getFunction("atof");
            auto* parsed = builder->CreateCall(atofFn, {arg}, "parsed_float");
            return convertTyped(parsed, TypeInfo::floatType(64), target, true,
                                "conversion");
        }

        if (from.kind == TypeInfo::Int || from.kind == TypeInfo::Float)
            return convertTyped(arg, from, target, true, "conversion");

        error("float() cannot convert this value");
        return nullptr;
    }

    llvm::Value* compileInput(const Call* call) {
        if (call->args.size() > 1) {
            error("input() takes at most one prompt argument");
        }
        if (!call->args.empty()) {
            ExprResult prompt = compileExpr(call->args[0].get());
            if (prompt.value) {
                if (!prompt.value->getType()->isPointerTy()) {
                    error("input() prompt must be a string");
                } else {
                    builder->CreateCall(module->getFunction("printf"),
                                        {getFormatString("%s"), prompt.value});
                }
            }
        }
        auto* i64Ty = llvm::Type::getInt64Ty(context);
        auto* i32Ty = llvm::Type::getInt32Ty(context);
        auto* initCap = llvm::ConstantInt::get(i64Ty, 1024);
        auto* mallocFn = module->getFunction("malloc");
        auto* reallocFn = module->getFunction("realloc");
        auto* getcharFn = module->getFunction("getchar");
        auto* buf0 = builder->CreateCall(mallocFn, {initCap}, "input_buf");
        emitAllocationCheck(buf0, "out of memory\n");

        llvm::BasicBlock* preBB   = builder->GetInsertBlock();
        llvm::BasicBlock* headBB  = llvm::BasicBlock::Create(
            context, "input_read", currentFunction);
        llvm::BasicBlock* checkBB = llvm::BasicBlock::Create(
            context, "input_check", currentFunction);
        llvm::BasicBlock* growBB  = llvm::BasicBlock::Create(
            context, "input_grow", currentFunction);
        llvm::BasicBlock* storeBB = llvm::BasicBlock::Create(
            context, "input_store", currentFunction);
        llvm::BasicBlock* doneBB  = llvm::BasicBlock::Create(
            context, "input_done", currentFunction);
        builder->CreateBr(headBB);

        builder->SetInsertPoint(headBB);
        auto* idxPhi = builder->CreatePHI(i64Ty, 2, "input_idx");
        auto* bufPhi = builder->CreatePHI(getInt8PtrTy(), 2, "input_ptr");
        auto* capPhi = builder->CreatePHI(i64Ty, 2, "input_cap");
        idxPhi->addIncoming(llvm::ConstantInt::get(i64Ty, 0), preBB);
        bufPhi->addIncoming(buf0, preBB);
        capPhi->addIncoming(initCap, preBB);

        auto* ch = builder->CreateCall(getcharFn, {}, "input_char");
        auto* isNewline = builder->CreateICmpEQ(
            ch, llvm::ConstantInt::get(i32Ty, 10), "is_nl");
        auto* isEof = builder->CreateICmpEQ(
            ch, llvm::ConstantInt::get(i32Ty, -1), "is_eof");
        auto* stop = builder->CreateOr(isNewline, isEof, "stop_read");
        builder->CreateCondBr(stop, doneBB, checkBB);

        builder->SetInsertPoint(checkBB);
        auto* capMinusOne = builder->CreateSub(
            capPhi, llvm::ConstantInt::get(i64Ty, 1), "cap_last");
        auto* needGrow = builder->CreateICmpUGE(idxPhi, capMinusOne, "need_grow");
        builder->CreateCondBr(needGrow, growBB, storeBB);

        builder->SetInsertPoint(growBB);
        auto* newCap = builder->CreateMul(
            capPhi, llvm::ConstantInt::get(i64Ty, 2), "new_cap");
        auto* newBuf = builder->CreateCall(reallocFn, {bufPhi, newCap}, "input_realloc");
        emitAllocationCheck(newBuf, "out of memory\n");
        llvm::BasicBlock* growEndBB = builder->GetInsertBlock();
        builder->CreateBr(storeBB);

        builder->SetInsertPoint(storeBB);
        auto* storeBufPhi = builder->CreatePHI(getInt8PtrTy(), 2, "store_buf");
        auto* storeCapPhi = builder->CreatePHI(i64Ty, 2, "store_cap");
        storeBufPhi->addIncoming(bufPhi, checkBB);
        storeBufPhi->addIncoming(newBuf, growEndBB);
        storeCapPhi->addIncoming(capPhi, checkBB);
        storeCapPhi->addIncoming(newCap, growEndBB);

        auto* slot = builder->CreateInBoundsGEP(
            llvm::Type::getInt8Ty(context), storeBufPhi, idxPhi, "input_slot");
        builder->CreateStore(builder->CreateTrunc(ch, llvm::Type::getInt8Ty(context)), slot);
        auto* nextIdx = builder->CreateAdd(
            idxPhi, llvm::ConstantInt::get(i64Ty, 1), "idx_next");
        builder->CreateBr(headBB);

        idxPhi->addIncoming(nextIdx, storeBB);
        bufPhi->addIncoming(storeBufPhi, storeBB);
        capPhi->addIncoming(storeCapPhi, storeBB);

        builder->SetInsertPoint(doneBB);
        auto* indexZero = llvm::ConstantInt::get(i64Ty, 0);
        auto* hasPrevious = builder->CreateICmpSGT(idxPhi, indexZero,
                                                   "has_previous");
        auto* previousIndex = builder->CreateSelect(
            hasPrevious,
            builder->CreateSub(idxPhi, llvm::ConstantInt::get(i64Ty, 1)),
            indexZero, "previous_index");
        auto* previousChar = builder->CreateLoad(
            llvm::Type::getInt8Ty(context),
            builder->CreateInBoundsGEP(llvm::Type::getInt8Ty(context), bufPhi,
                                       previousIndex, "previous_char_ptr"),
            "previous_char");
        auto* isCarriageReturn = builder->CreateICmpEQ(
            previousChar,
            llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), '\r'),
            "is_carriage_return");
        auto* stripCarriageReturn =
            builder->CreateAnd(hasPrevious, isCarriageReturn,
                               "strip_carriage_return");
        auto* finalIndex = builder->CreateSelect(
            stripCarriageReturn, previousIndex, idxPhi, "input_final_index");
        auto* endSlot = builder->CreateInBoundsGEP(
            llvm::Type::getInt8Ty(context), bufPhi, finalIndex, "input_end");
        builder->CreateStore(
            llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0), endSlot);
        return bufPhi;
    }

    llvm::Value* concatStrings(llvm::Value* left, llvm::Value* right) {
        auto strlenFn = module->getFunction("strlen");
        auto lenL = builder->CreateCall(strlenFn, {left});
        auto lenR = builder->CreateCall(strlenFn, {right});
        auto total = builder->CreateAdd(builder->CreateAdd(lenL, lenR),
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));
        auto mallocFn = module->getFunction("malloc");
        auto result = builder->CreateCall(mallocFn, {total});
        auto strcpyFn = module->getFunction("strcpy");
        builder->CreateCall(strcpyFn, {result, left});
        auto strcatFn = module->getFunction("strcat");
        builder->CreateCall(strcatFn, {result, right});
        return result;
    }

    // Indexing a string yields a newly allocated one-byte string. The index is
    // a byte offset into the UTF-8 buffer.
    llvm::Value* compileStringIndex(llvm::Value* str, const ASTNode* indexNode) {
        ExprResult indexResult = compileExpr(indexNode);
        if (!indexResult.value) return nullptr;
        auto* index = indexResult.value;
        if (!index->getType()->isIntegerTy()) {
            error("string index must be an integer");
            return nullptr;
        }
        TypeInfo indexType = indexResult.type;
        auto* length = builder->CreateCall(
            module->getFunction("strlen"), {str}, "str_len");
        index = emitBoundsCheckedIndex(index, length, !indexType.isUnsigned,
                                       "string");

        auto* i8Ty = llvm::Type::getInt8Ty(context);
        auto* charPtr = builder->CreateInBoundsGEP(i8Ty, str, index,
                                                   "str_char_ptr");
        auto* ch = builder->CreateLoad(i8Ty, charPtr, "str_char");

        auto* mallocFn = module->getFunction("malloc");
        auto* result = builder->CreateCall(mallocFn, {
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 2)
        }, "char_str");
        auto* offset0 = llvm::ConstantInt::get(
            llvm::Type::getInt32Ty(context), 0);
        auto* offset1 = llvm::ConstantInt::get(
            llvm::Type::getInt32Ty(context), 1);
        auto* charSlot = builder->CreateInBoundsGEP(i8Ty, result, offset0,
                                                    "char_slot");
        builder->CreateStore(ch, charSlot);
        auto* endSlot = builder->CreateInBoundsGEP(i8Ty, result, offset1,
                                                   "char_end");
        builder->CreateStore(
            llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0), endSlot);
        return result;
    }

    llvm::Value* callStrcmp(llvm::Value* left, llvm::Value* right) {
        auto strcmpFn = module->getOrInsertFunction("strcmp",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(context),
                                    {getInt8PtrTy(), getInt8PtrTy()}, false));
        auto cmp = builder->CreateCall(strcmpFn, {left, right});
        auto cmpZero = builder->CreateICmpEQ(cmp,
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0));
        return builder->CreateZExt(cmpZero, llvm::Type::getInt32Ty(context));
    }

    static std::string targetVarName(const ASTNode* node) {
        if (node->type == NodeType::Variable)
            return static_cast<const Variable*>(node)->name;
        if (node->type == NodeType::IndexExpr)
            return targetVarName(static_cast<const IndexExpr*>(node)->base.get());
        return "";
    }

    llvm::Value* compileLValue(const ASTNode* node, TypeInfo& outTy) {
        if (node->type == NodeType::Variable) {
            auto* var = static_cast<const Variable*>(node);
            if (lookupConst(var->name)) {
                error("cannot modify constant '" + var->name + "'");
                return nullptr;
            }
            auto* alloca = lookupVar(var->name);
            if (!alloca) {
                error("unknown variable '" + var->name + "'");
                return nullptr;
            }
            outTy = lookupVarType(var->name);
            return alloca;
        }
        if (node->type == NodeType::IndexExpr) {
            auto* ix = static_cast<const IndexExpr*>(node);
            TypeInfo baseTy;
            auto* basePtr = compileLValue(ix->base.get(), baseTy);
            if (!basePtr) return nullptr;
            if (baseTy.kind == TypeInfo::Str) {
                error("cannot assign to a character of a string; "
                      "strings are immutable");
                return nullptr;
            }
            if (baseTy.kind != TypeInfo::Array || !baseTy.elem) {
                error("cannot index a non-array value");
                return nullptr;
            }
            ExprResult indexResult = compileExpr(ix->index.get());
            if (!indexResult.value) return nullptr;
            auto* index = indexResult.value;
            if (!index->getType()->isIntegerTy()) {
                error("array index must be an integer");
                return nullptr;
            }
            TypeInfo indexType = indexResult.type;
            index = emitBoundsCheckedIndex(
                index,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                       baseTy.count),
                !indexType.isUnsigned, "array");
            outTy = *baseTy.elem;
            return builder->CreateInBoundsGEP(
                llvmTypeFor(baseTy), basePtr,
                {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0), index},
                "elem_ptr");
        }
        error("invalid assignment target");
        return nullptr;
    }

    bool compileArrayElements(const ArrayLiteral* lit, const std::string& where,
                              std::vector<llvm::Value*>& values,
                              std::vector<TypeInfo>& types) {
        for (auto& element : lit->elements) {
            ExprResult elementResult = compileExpr(element.get());
            if (!elementResult.value) return false;
            auto* value = elementResult.value;
            TypeInfo type = elementResult.type;
            if (type.kind == TypeInfo::Void || type.kind == TypeInfo::Array) {
                error("invalid element in the initializer of " + where);
                return false;
            }
            values.push_back(value);
            types.push_back(type);
        }
        return true;
    }

    TypeInfo inferArrayElementType(std::vector<llvm::Value*>& values,
                                   std::vector<TypeInfo>& types,
                                   const std::string& where, bool& ok) {
        ok = false;
        if (values.empty()) {
            error("array literal for " + where + " cannot be empty");
            return TypeInfo{};
        }
        TypeInfo result = types[0];
        llvm::Value* representative = values[0];
        for (size_t i = 1; i < values.size(); ++i) {
            TypeInfo rightType = types[i];
            llvm::Value* rightValue = values[i];
            if (result.kind == TypeInfo::Int &&
                rightType.kind == TypeInfo::Int &&
                result.isUnsigned != rightType.isUnsigned) {
                const std::string& signedName =
                    result.isUnsigned ? rightType.name() : result.name();
                const std::string& unsignedName =
                    result.isUnsigned ? result.name() : rightType.name();
                error(where + ": cannot mix signed '" + signedName +
                      "' with unsigned '" + unsignedName + "' in an array literal");
                return TypeInfo{};
            }
            TypeInfo merged;
            std::string mergeError;
            if (!mergeNumericTypes(result, rightType, representative, rightValue,
                                   merged, mergeError)) {
                error(where + ": " + mergeError);
                return TypeInfo{};
            }
            result = merged;
            if (!llvm::isa<llvm::ConstantInt>(rightValue) &&
                !llvm::isa<llvm::ConstantFP>(rightValue) &&
                rightType.kind != TypeInfo::Str)
                representative = rightValue;
        }
        ok = true;
        return result;
    }

    llvm::Value* buildArrayFromValues(const std::vector<llvm::Value*>& values,
                                      const std::vector<TypeInfo>& types,
                                      const TypeInfo& arrayType,
                                      const std::string& where, bool& failed) {
        failed = false;
        if (!arrayType.elem) {
            error(where + " has an invalid array type");
            failed = true;
            return nullptr;
        }
        std::vector<llvm::Value*> elems;
        for (size_t i = 0; i < values.size(); ++i) {
            auto* value = convertTyped(values[i], types[i], *arrayType.elem,
                                       false, where + " element " +
                                       std::to_string(i + 1));
            if (!value || value->getType() != llvmTypeFor(*arrayType.elem)) {
                failed = true;
                return nullptr;
            }
            elems.push_back(value);
        }

        bool allConstant = true;
        for (auto* value : elems)
            if (!llvm::isa<llvm::Constant>(value)) allConstant = false;

        auto* llvmArrayTy = llvm::cast<llvm::ArrayType>(llvmTypeFor(arrayType));
        if (allConstant) {
            std::vector<llvm::Constant*> constants;
            for (auto* value : elems)
                constants.push_back(llvm::cast<llvm::Constant>(value));
            return llvm::ConstantArray::get(llvmArrayTy, constants);
        }

        llvm::Value* aggregate = llvm::UndefValue::get(llvmArrayTy);
        for (size_t i = 0; i < elems.size(); ++i) {
            aggregate = builder->CreateInsertValue(
                aggregate, elems[i], {static_cast<unsigned>(i)}, "elem_init");
        }
        return aggregate;
    }

    // Array values are handled by value: an array variable is loaded as a whole
    // aggregate, an array literal is materialized at the expected type, and any
    // other expression (such as a call) must produce exactly the expected type.
    llvm::Value* compileArrayValue(const ASTNode* node, const TypeInfo& expected,
                                   const std::string& where) {
        if (node->type == NodeType::ArrayLiteral) {
            auto* lit = static_cast<const ArrayLiteral*>(node);
            if (lit->elements.size() != expected.count) {
                error(where + " expects " + std::to_string(expected.count) +
                      " element(s), but the array literal has " +
                      std::to_string(lit->elements.size()));
                return nullptr;
            }
            std::vector<llvm::Value*> values;
            std::vector<TypeInfo> types;
            if (!compileArrayElements(lit, where, values, types)) return nullptr;
            bool failed = false;
            auto* value = buildArrayFromValues(values, types, expected, where,
                                               failed);
            return failed ? nullptr : value;
        }

        if (node->type == NodeType::Variable) {
            auto* var = static_cast<const Variable*>(node);
            auto* alloca = lookupVar(var->name);
            if (!alloca) {
                error("unknown variable '" + var->name + "'");
                return nullptr;
            }
            if (lookupVarType(var->name) != expected) {
                error(where + " requires an array of the exact expected type; '" +
                      var->name + "' does not match");
                return nullptr;
            }
            return builder->CreateLoad(llvmTypeFor(expected), alloca, var->name);
        }

        ExprResult result = compileExpr(node);
        if (!result.value) return nullptr;
        if (result.type != expected) {
            error(where + " requires an array of the exact expected type; "
                  "the value does not match");
            return nullptr;
        }
        return result.value;
    }

    ExprResult compileExpr(const ASTNode* node) {
        TypeInfo type;
        bool fresh = false;
        auto* value = compileExprTyped(node, type, fresh);
        if (!value || type.kind != TypeInfo::Str) fresh = false;
        return {value, value ? type : TypeInfo{}, fresh};
    }

    llvm::Value* compileExprTyped(const ASTNode* node, TypeInfo& outType,
                                  bool& outFresh) {
        ScopedLocation guard(*this, node);
        outFresh = false;
        switch (node->type) {
            case NodeType::Number: {
                auto* num = static_cast<const Number*>(node);
                bool negative = !num->value.empty() && num->value[0] == '-';
                std::string digits = negative ? num->value.substr(1) : num->value;
                if (num->value.find('.') != std::string::npos) {
                    double number = 0.0;
                    try {
                        size_t consumed = 0;
                        number = std::stod(num->value, &consumed);
                        if (consumed != num->value.size())
                            throw std::invalid_argument("trailing characters");
                    } catch (...) {
                        error("invalid floating-point literal '" + num->value + "'");
                        return nullptr;
                    }
                    outType = TypeInfo::floatType(64);
                    return llvm::ConstantFP::get(
                        llvm::Type::getDoubleTy(context), number);
                }
                uint64_t value = 0;
                for (char c : digits) {
                    unsigned digit = static_cast<unsigned>(c - '0');
                    if (value > (UINT64_MAX - digit) / 10) {
                        error("integer literal '" + num->value + "' is too large");
                        return nullptr;
                    }
                    value = value * 10 + digit;
                }
                if (negative) {
                    if (value <= static_cast<uint64_t>(INT32_MAX) + 1ull) {
                        llvm::APInt wide(32, value);
                        outType = TypeInfo::intType(32, false);
                        return llvm::ConstantInt::get(
                            llvm::Type::getInt32Ty(context), -wide);
                    }
                    if (value <= (static_cast<uint64_t>(INT64_MAX) + 1ull)) {
                        llvm::APInt wide(64, value);
                        outType = TypeInfo::intType(64, false);
                        return llvm::ConstantInt::get(
                            llvm::Type::getInt64Ty(context), -wide);
                    }
                    llvm::APInt wide(64, value);
                    outType = TypeInfo::intType(64, true);
                    return llvm::ConstantInt::get(
                        llvm::Type::getInt64Ty(context), -wide);
                }
                if (value <= static_cast<uint64_t>(INT32_MAX)) {
                    outType = TypeInfo::intType(32, false);
                    return llvm::ConstantInt::get(
                        llvm::Type::getInt32Ty(context), value);
                }
                if (value <= static_cast<uint64_t>(INT64_MAX)) {
                    outType = TypeInfo::intType(64, false);
                    return llvm::ConstantInt::get(
                        llvm::Type::getInt64Ty(context), value);
                }
                outType = TypeInfo::intType(64, true);
                return llvm::ConstantInt::get(
                    llvm::Type::getInt64Ty(context), value);
            }
            case NodeType::StringLit: {
                auto* str = static_cast<const StringLiteral*>(node);
                outType = TypeInfo::strType();
                return builder->CreateGlobalString(str->value, "str_lit");
            }
            case NodeType::Variable: {
                auto* var = static_cast<const Variable*>(node);
                auto* constant = lookupConst(var->name);
                if (constant) {
                    outType = lookupConstType(var->name);
                    return constant;
                }
                auto* alloca = lookupVar(var->name);
                if (alloca) {
                    outType = lookupVarType(var->name);
                    if (outType.kind == TypeInfo::Array) {
                        error("array '" + var->name +
                              "' cannot be used as a value here; index it, "
                              "return it, or pass it to an array parameter");
                        return nullptr;
                    }
                    return builder->CreateLoad(llvmTypeFor(outType), alloca,
                                               var->name);
                }
                error("unknown variable '" + var->name + "'");
                return nullptr;
            }
            case NodeType::IndexExpr: {
                auto* ix = static_cast<const IndexExpr*>(node);

                if (ix->base->type == NodeType::Variable) {
                    auto* var = static_cast<const Variable*>(ix->base.get());
                    if (!lookupConst(var->name)) {
                        auto* alloca = lookupVar(var->name);
                        TypeInfo varType = lookupVarType(var->name);
                        if (alloca && varType.kind == TypeInfo::Array) {
                            TypeInfo elemType;
                            auto* ptr = compileLValue(node, elemType);
                            if (!ptr) return nullptr;
                            outType = elemType;
                            return builder->CreateLoad(
                                llvmTypeFor(elemType), ptr, "elem");
                        }
                    }
                }

                ExprResult baseResult = compileExpr(ix->base.get());
                if (!baseResult.value) return nullptr;
                auto* base = baseResult.value;
                TypeInfo baseType = baseResult.type;
                if (baseType.kind == TypeInfo::Str) {
                    outType = TypeInfo::strType();
                    outFresh = true;
                    return compileStringIndex(base, ix->index.get());
                }
                if (baseType.kind != TypeInfo::Array || !baseType.elem) {
                    error("cannot index a value that is neither an array nor a string");
                    return nullptr;
                }

                ExprResult indexResult = compileExpr(ix->index.get());
                if (!indexResult.value) return nullptr;
                auto* index = indexResult.value;
                if (!index->getType()->isIntegerTy()) {
                    error("array index must be an integer");
                    return nullptr;
                }
                TypeInfo indexType = indexResult.type;
                index = emitBoundsCheckedIndex(
                    index,
                    llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                           baseType.count),
                    !indexType.isUnsigned, "array");

                auto* arrTy = llvm::cast<llvm::ArrayType>(llvmTypeFor(baseType));
                auto* tmp = createEntryAlloca(arrTy, "array_value");
                builder->CreateStore(base, tmp);
                auto* ptr = builder->CreateInBoundsGEP(
                    arrTy, tmp,
                    {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0),
                     index},
                    "elem_ptr");
                outType = *baseType.elem;
                return builder->CreateLoad(llvmTypeFor(outType), ptr, "elem");
            }
            case NodeType::ArrayLiteral:
                error("an array literal can only be used to initialize an array, "
                      "pass an array argument, or return an array value");
                return nullptr;
            case NodeType::UnaryOp: {
                auto* unary = static_cast<const UnaryOp*>(node);
                ExprResult operandResult = compileExpr(unary->operand.get());
                if (!operandResult.value) return nullptr;
                auto* operand = operandResult.value;
                TypeInfo operandType = operandResult.type;
                if (unary->op == "-") {
                    if (operandType.kind == TypeInfo::Int) {
                        outType = operandType;
                        return builder->CreateNeg(operand, "negtmp");
                    }
                    if (operandType.kind == TypeInfo::Float) {
                        outType = operandType;
                        return builder->CreateFNeg(operand, "fnegtmp");
                    }
                    error("unary '-' cannot be applied to this type");
                    return nullptr;
                }
                error("unknown unary operator '" + unary->op + "'");
                return nullptr;
            }
            case NodeType::BinaryOp: {
                auto* binary = static_cast<const BinaryOp*>(node);
                std::string op = binary->op;

                if (op == "&&" || op == "||") {
                    ExprResult leftResult = compileExpr(binary->left.get());
                    if (!leftResult.value) return nullptr;
                    auto* left = leftResult.value;
                    auto* leftBool = toBool(left);
                    if (!leftBool) return nullptr;
                    llvm::BasicBlock* leftEndBB = builder->GetInsertBlock();

                    llvm::BasicBlock* rhsBB = llvm::BasicBlock::Create(
                        context, "logic_rhs", currentFunction);
                    llvm::BasicBlock* endBB = llvm::BasicBlock::Create(
                        context, "logic_end", currentFunction);
                    if (op == "&&")
                        builder->CreateCondBr(leftBool, rhsBB, endBB);
                    else
                        builder->CreateCondBr(leftBool, endBB, rhsBB);

                    builder->SetInsertPoint(rhsBB);
                    ExprResult rightResult = compileExpr(binary->right.get());
                    if (!rightResult.value) return nullptr;
                    auto* right = rightResult.value;
                    auto* rightBool = toBool(right);
                    if (!rightBool) return nullptr;
                    auto* rightValue = builder->CreateZExt(
                        rightBool, llvm::Type::getInt32Ty(context),
                        "logic_zext");
                    auto* rightEndBB = builder->GetInsertBlock();
                    builder->CreateBr(endBB);

                    builder->SetInsertPoint(endBB);
                    auto* phi = builder->CreatePHI(
                        llvm::Type::getInt32Ty(context), 2, "logic_phi");
                    phi->addIncoming(
                        llvm::ConstantInt::get(
                            llvm::Type::getInt32Ty(context),
                            op == "&&" ? 0 : 1),
                        leftEndBB);
                    phi->addIncoming(rightValue, rightEndBB);
                    outType = TypeInfo::intType(32, false);
                    return phi;
                }

                ExprResult leftResult = compileExpr(binary->left.get());
                if (!leftResult.value) return nullptr;
                ExprResult rightResult = compileExpr(binary->right.get());
                if (!rightResult.value) return nullptr;
                auto* left = leftResult.value;
                auto* right = rightResult.value;
                TypeInfo leftType = leftResult.type;
                TypeInfo rightType = rightResult.type;

                if (leftType.kind == TypeInfo::Array ||
                    rightType.kind == TypeInfo::Array) {
                    error("arrays cannot be used with operator '" + op + "'");
                    return nullptr;
                }

                if (op == ">" || op == "<" || op == "==" || op == "!=" ||
                    op == ">=" || op == "<=") {
                    if (leftType.kind == TypeInfo::Str ||
                        rightType.kind == TypeInfo::Str) {
                        if (leftType.kind == TypeInfo::Str &&
                            rightType.kind == TypeInfo::Str) {
                            if (op == "==" || op == "!=") {
                                auto* equal = callStrcmp(left, right);
                                if (op == "!=") {
                                    equal = builder->CreateXor(
                                        equal,
                                        llvm::ConstantInt::get(
                                            llvm::Type::getInt32Ty(context), 1),
                                        "cmpnot");
                                }
                                outType = TypeInfo::intType(32, false);
                                return equal;
                            }
                            error("string comparison with '" + op +
                                  "' is not allowed; use only == or !=");
                            return nullptr;
                        }
                        error("cannot compare a string with a non-string value");
                        return nullptr;
                    }

                    TypeInfo commonType;
                    std::string mergeError;
                    if (!mergeNumericTypes(leftType, rightType, left, right,
                                           commonType, mergeError)) {
                        error(mergeError);
                        return nullptr;
                    }
                    left = convertTyped(left, leftType, commonType, false,
                                        "comparison");
                    if (!left) return nullptr;
                    right = convertTyped(right, rightType, commonType, false,
                                         "comparison");
                    if (!right) return nullptr;

                    llvm::Value* cmp = nullptr;
                    if (commonType.kind == TypeInfo::Int) {
                        bool unsignedType = commonType.isUnsigned;
                        if (op == ">")
                            cmp = unsignedType
                                ? builder->CreateICmpUGT(left, right, "cmpgt")
                                : builder->CreateICmpSGT(left, right, "cmpgt");
                        else if (op == "<")
                            cmp = unsignedType
                                ? builder->CreateICmpULT(left, right, "cmplt")
                                : builder->CreateICmpSLT(left, right, "cmplt");
                        else if (op == "==")
                            cmp = builder->CreateICmpEQ(left, right, "cmpeq");
                        else if (op == "!=")
                            cmp = builder->CreateICmpNE(left, right, "cmpne");
                        else if (op == ">=")
                            cmp = unsignedType
                                ? builder->CreateICmpUGE(left, right, "cmpge")
                                : builder->CreateICmpSGE(left, right, "cmpge");
                        else if (op == "<=")
                            cmp = unsignedType
                                ? builder->CreateICmpULE(left, right, "cmple")
                                : builder->CreateICmpSLE(left, right, "cmple");
                    } else {
                        if (op == ">")
                            cmp = builder->CreateFCmpOGT(left, right, "fcmpgt");
                        else if (op == "<")
                            cmp = builder->CreateFCmpOLT(left, right, "fcmplt");
                        else if (op == "==")
                            cmp = builder->CreateFCmpOEQ(left, right, "fcmpeq");
                        else if (op == "!=")
                            cmp = builder->CreateFCmpUNE(left, right, "fcmpne");
                        else if (op == ">=")
                            cmp = builder->CreateFCmpOGE(left, right, "fcmpge");
                        else if (op == "<=")
                            cmp = builder->CreateFCmpOLE(left, right, "fcmple");
                    }
                    outType = TypeInfo::intType(32, false);
                    return builder->CreateZExt(
                        cmp, llvm::Type::getInt32Ty(context), "cmp_zext");
                }

                if (leftType.kind == TypeInfo::Str ||
                    rightType.kind == TypeInfo::Str) {
                    if (op == "+" && leftType.kind == TypeInfo::Str &&
                        rightType.kind == TypeInfo::Str) {
                        outType = TypeInfo::strType();
                        std::string leftText;
                        std::string rightText;
                        if (getConstantString(left, leftText) &&
                            getConstantString(right, rightText)) {
                            outFresh = false;
                            return builder->CreateGlobalString(
                                leftText + rightText, "str_const");
                        }
                        outFresh = true;
                        return concatStrings(left, right);
                    }
                    error("operator '" + op + "' cannot be applied to a string");
                    return nullptr;
                }

                TypeInfo commonType;
                std::string mergeError;
                if (!mergeNumericTypes(leftType, rightType, left, right,
                                       commonType, mergeError)) {
                    error(mergeError);
                    return nullptr;
                }
                left = convertTyped(left, leftType, commonType, false,
                                    "arithmetic");
                if (!left) return nullptr;
                right = convertTyped(right, rightType, commonType, false,
                                     "arithmetic");
                if (!right) return nullptr;
                outType = commonType;

                if (commonType.kind == TypeInfo::Int) {
                    if (op == "+") return builder->CreateAdd(left, right, "addtmp");
                    if (op == "-") return builder->CreateSub(left, right, "subtmp");
                    if (op == "*") return builder->CreateMul(left, right, "multmp");
                    if (op == "/")
                        return emitCheckedDivision(left, right, commonType);
                } else if (commonType.kind == TypeInfo::Float) {
                    if (op == "+") return builder->CreateFAdd(left, right, "faddtmp");
                    if (op == "-") return builder->CreateFSub(left, right, "fsubtmp");
                    if (op == "*") return builder->CreateFMul(left, right, "fmultmp");
                    if (op == "/") return builder->CreateFDiv(left, right, "fdivtmp");
                }
                return nullptr;
            }
            case NodeType::Call: {
                auto* call = static_cast<const Call*>(node);
                if (call->name == "input") {
                    outType = TypeInfo::strType();
                    outFresh = true;
                    return compileInput(call);
                }
                if (call->name == "str") {
                    if (call->args.size() != 1) {
                        error("str() expects one argument");
                        return nullptr;
                    }
                    ExprResult argument = compileExpr(call->args[0].get());
                    if (!argument.value) return nullptr;
                    auto* arg = argument.value;
                    TypeInfo argType = argument.type;
                    outType = TypeInfo::strType();
                    outFresh = argType.kind != TypeInfo::Str;
                    return compileStr(arg, argType);
                }
                if (call->name == "int") {
                    outType = TypeInfo::intType(conversionWidth(call, 32), false);
                    return compileIntegerConversion(call, false);
                }
                if (call->name == "uint") {
                    outType = TypeInfo::intType(conversionWidth(call, 32), true);
                    return compileIntegerConversion(call, true);
                }
                if (call->name == "float") {
                    outType = TypeInfo::floatType(conversionWidth(call, 64));
                    return compileFloat(call);
                }

                auto* fn = module->getFunction(call->name);
                if (!fn) {
                    error("unknown function '" + call->name + "'");
                    return nullptr;
                }
                TypeInfo returnType = TypeInfo::voidType();
                auto returnIt = functionReturnTypes.find(call->name);
                if (returnIt != functionReturnTypes.end())
                    returnType = returnIt->second;

                auto paramsIt = functionParamTypes.find(call->name);
                if (call->args.size() != fn->arg_size()) {
                    error("function '" + call->name + "' expects " +
                          std::to_string(fn->arg_size()) +
                          " argument(s), got " +
                          std::to_string(call->args.size()));
                    return nullptr;
                }
                std::vector<llvm::Value*> args;
                for (size_t i = 0; i < call->args.size(); ++i) {
                    TypeInfo paramType;
                    if (paramsIt != functionParamTypes.end() &&
                        i < paramsIt->second.size())
                        paramType = paramsIt->second[i];
                    std::string where = "argument " + std::to_string(i + 1) +
                                        " of function '" + call->name + "'";
                    llvm::Value* value = nullptr;
                    if (paramType.kind == TypeInfo::Array) {
                        value = compileArrayValue(call->args[i].get(),
                                                  paramType, where);
                    } else {
                        ExprResult argument = compileExpr(call->args[i].get());
                        value = argument.value;
                        if (value) {
                            TypeInfo argType = argument.type;
                            if (argType.kind == TypeInfo::Array) {
                                error(where + " is an array, but the parameter is "
                                      "not an array");
                                return nullptr;
                            }
                            value = convertTyped(value, argType, paramType,
                                                 false, where);
                            if (value &&
                                value->getType() != llvmTypeFor(paramType))
                                return nullptr;
                        }
                    }
                    if (!value) return nullptr;
                    args.push_back(value);
                }
                outType = returnType;
                outFresh = false;
                if (returnType.kind == TypeInfo::Void)
                    return builder->CreateCall(fn, args);
                return builder->CreateCall(fn, args, "calltmp");
            }
            default:
                return nullptr;
        }
    }
    void emitPrintValue(llvm::Value* value, const TypeInfo& type) {
        std::string format;
        if (type.kind == TypeInfo::Int) {
            if (type.bits > 64) {
                format = "%s";
                value = compileStr(value, type);
            } else {
                format = type.isUnsigned ? "%llu" : "%lld";
                if (type.bits < 64) {
                    value = type.isUnsigned
                        ? builder->CreateZExt(
                              value, llvm::Type::getInt64Ty(context))
                        : builder->CreateSExt(
                              value, llvm::Type::getInt64Ty(context));
                }
            }
        } else if (type.kind == TypeInfo::Float) {
            if (type.bits == 128) {
                declareQuadMathFunctions();
                llvm::Type* bufferType = llvm::ArrayType::get(
                    llvm::Type::getInt8Ty(context), 5120);
                auto* buffer = createEntryAlloca(bufferType, "f128_buf");
                auto* bufferPtr =
                    builder->CreatePointerCast(buffer, getInt8PtrTy());
                builder->CreateCall(module->getFunction("quadmath_snprintf"), {
                    bufferPtr,
                    llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 5120),
                    getFormatString("%Qf"),
                    value
                });
                value = bufferPtr;
                format = "%s";
            } else {
                format = "%f";
            }
            if (type.bits == 16 || type.bits == 32)
                value = builder->CreateFPExt(
                    value, llvm::Type::getDoubleTy(context));
        } else if (type.kind == TypeInfo::Str) {
            format = "%s";
        } else if (type.kind == TypeInfo::Array) {
            error("print() cannot print an array");
            return;
        } else {
            error("print() cannot print this value");
            return;
        }

        auto* formatString = getFormatString(format);
        builder->CreateCall(module->getFunction("printf"),
                            {formatString, value});
    }

    void compileStmt(const ASTNode* stmt) {
        ScopedLocation guard(*this, stmt);
        switch (stmt->type) {
            case NodeType::FunctionDecl:
                break;

            case NodeType::ReturnStmt: {
                auto* rs = static_cast<const ReturnStmt*>(stmt);
                if (inMain) {
                    error("'return' outside of a function");
                    break;
                }

                bool emitted = false;
                if (currentReturnInfo.kind == TypeInfo::Void) {
                    if (rs->value) {
                        error("'return' with a value inside a void function");
                    } else {
                        builder->CreateRetVoid();
                        emitted = true;
                    }
                } else {
                    llvm::Value* value = nullptr;
                    if (!rs->value) {
                        error("'return' without a value inside a non-void function");
                    } else {
                        std::string where = "return value of function '" +
                                            currentFunction->getName().str() + "'";
                        if (currentReturnInfo.kind == TypeInfo::Array) {
                            value = compileArrayValue(rs->value.get(),
                                                      currentReturnInfo, where);
                        } else {
                            ExprResult expression = compileExpr(rs->value.get());
                            value = expression.value;
                            if (value) {
                                TypeInfo valueType = expression.type;
                                if (valueType.kind == TypeInfo::Void) {
                                    error("cannot return a void value");
                                    value = nullptr;
                                } else if (valueType.kind == TypeInfo::Array) {
                                    error("cannot return an array from a function "
                                          "returning '" +
                                          currentReturnInfo.name() + "'");
                                    value = nullptr;
                                } else {
                                    value = convertTyped(value, valueType,
                                                         currentReturnInfo, false,
                                                         where);
                                }
                            }
                        }
                    }
                    if (value) {
                        builder->CreateRet(value);
                        emitted = true;
                    }
                }
                if (emitted) {
                    llvm::BasicBlock* dummy = llvm::BasicBlock::Create(
                        context, "after_ret", currentFunction);
                    builder->SetInsertPoint(dummy);
                }
                break;
            }

            case NodeType::VarDecl: {
                auto* vd = static_cast<const VarDecl*>(stmt);
                TypeInfo declared;
                bool hasDeclared = !vd->type.empty();
                bool declarationFailed = false;
                if (hasDeclared) {
                    std::string parseError;
                    if (!parseTypeInfo(vd->type, declared, parseError)) {
                        error(parseError);
                        hasDeclared = false;
                        declarationFailed = true;
                    }
                }

                llvm::Value* initVal = nullptr;
                bool initFailed = false;
                bool initFresh = false;

                if (vd->init && vd->init->type == NodeType::ArrayLiteral) {
                    auto* lit = static_cast<const ArrayLiteral*>(vd->init.get());
                    if (hasDeclared && declared.kind != TypeInfo::Array) {
                        error("variable '" + vd->name + "' of type '" +
                              vd->type +
                              "' cannot be initialized with an array literal");
                        initFailed = true;
                    } else {
                        std::vector<llvm::Value*> values;
                        std::vector<TypeInfo> types;
                        if (!compileArrayElements(
                                lit, "array '" + vd->name + "'", values, types)) {
                            initFailed = true;
                        } else {
                            TypeInfo arrayType;
                            if (hasDeclared) {
                                if (lit->elements.size() != declared.count) {
                                    error("array '" + vd->name + "' expects " +
                                          std::to_string(declared.count) +
                                          " element(s), but the initializer has " +
                                          std::to_string(lit->elements.size()));
                                    initFailed = true;
                                } else {
                                    arrayType = declared;
                                }
                            } else {
                                bool ok = false;
                                TypeInfo elem = inferArrayElementType(
                                    values, types, "array '" + vd->name + "'",
                                    ok);
                                if (!ok) {
                                    initFailed = true;
                                } else {
                                    arrayType = TypeInfo::arrayType(
                                        elem,
                                        static_cast<unsigned>(lit->elements.size()));
                                }
                            }
                            if (!initFailed) {
                                initVal = buildArrayFromValues(
                                    values, types, arrayType,
                                    "array '" + vd->name + "'", initFailed);
                                if (!initFailed) {
                                    declared = arrayType;
                                    hasDeclared = true;
                                }
                            }
                        }
                    }
                } else if (vd->init) {
                    if (hasDeclared && declared.kind == TypeInfo::Array) {
                        initVal = compileArrayValue(
                            vd->init.get(), declared,
                            "initializer of array '" + vd->name + "'");
                        if (!initVal) initFailed = true;
                    } else {
                        ExprResult initializer = compileExpr(vd->init.get());
                        initVal = initializer.value;
                        initFresh = initializer.fresh;
                        if (!initVal) {
                            initFailed = true;
                        } else {
                            TypeInfo initType = initializer.type;
                            if (initType.kind == TypeInfo::Void) {
                                error("variable '" + vd->name +
                                      "' cannot be initialized with a void value");
                                initVal = nullptr;
                                initFailed = true;
                            } else if (initType.kind == TypeInfo::Array) {
                                if (!hasDeclared) {
                                    declared = initType;
                                    hasDeclared = true;
                                } else {
                                    error("variable '" + vd->name +
                                          "' of type '" + declared.name() +
                                          "' cannot be initialized with an array "
                                          "value");
                                    initVal = nullptr;
                                    initFailed = true;
                                }
                            } else if (!hasDeclared) {
                                declared = initType;
                                hasDeclared = true;
                            } else {
                                initVal = convertTyped(
                                    initVal, initType, declared, false,
                                    "initializer of variable '" + vd->name + "'");
                                if (!initVal) initFailed = true;
                            }
                        }
                    }
                }

                if (!hasDeclared) {
                    declared = TypeInfo::intType(32, false);
                    hasDeclared = true;
                }
                if (declared.kind == TypeInfo::Void) {
                    error("variable '" + vd->name + "' cannot be of type void");
                    declarationFailed = true;
                }
                if (initFailed || declarationFailed) break;

                llvm::Type* ty = llvmTypeFor(declared);
                llvm::Value* storage = nullptr;
                if (inMain && scopes.size() == 1) {
                    storage = new llvm::GlobalVariable(
                        *module, ty, false, llvm::GlobalValue::InternalLinkage,
                        getDefaultConstant(declared),
                        "__vn_g_" + vd->name);
                } else {
                    storage = createEntryAlloca(ty, vd->name);
                }
                if (!declareVar(vd->name, storage, declared)) break;
                if (declared.kind == TypeInfo::Str &&
                    appendSafeVars.count(vd->name)) {
                    auto prepared = preparedAppendState.find(vd->name);
                    if (prepared != preparedAppendState.end()) {
                        llvm::Value* ownedFlag = prepared->second.first;
                        llvm::Value* capacity = prepared->second.second;
                        auto* previous = builder->CreateLoad(
                            getInt8PtrTy(), storage, "previous_string");
                        auto* previousOwned = builder->CreateLoad(
                            llvm::Type::getInt1Ty(context), ownedFlag,
                            "previous_owned");
                        emitFreeIfOwned(previous, previousOwned);
                        builder->CreateStore(
                            llvm::ConstantInt::getFalse(context), ownedFlag);
                        builder->CreateStore(
                            llvm::ConstantInt::get(
                                llvm::Type::getInt64Ty(context), 0),
                            capacity);
                        attachAppendState(vd->name, ownedFlag, capacity);
                    }
                }

                if (initVal) {
                    if (initVal->getType() == ty)
                        builder->CreateStore(initVal, storage);
                } else if (!initFailed) {
                    storeDefaultValue(storage, declared);
                }
                if (declared.kind == TypeInfo::Str && initFresh) {
                    const Symbol* symbol = lookupSymbol(vd->name);
                    if (symbol && symbol->ownedFlag)
                        builder->CreateStore(
                            llvm::ConstantInt::getTrue(context),
                            symbol->ownedFlag);
                }
                break;
            }

            case NodeType::ConstDecl: {
                auto* cd = static_cast<const ConstDecl*>(stmt);
                if (cd->init && cd->init->type == NodeType::ArrayLiteral) {
                    error("constant arrays are not supported");
                    break;
                }
                if (!cd->init) break;
                ExprResult constantValue = compileExpr(cd->init.get());
                auto* val = constantValue.value;
                if (!val) break;
                if (!llvm::isa<llvm::Constant>(val)) {
                    error("initializer for constant '" + cd->name +
                          "' is not a constant expression");
                    break;
                }
                TypeInfo valueType = constantValue.type;
                if (valueType.kind == TypeInfo::Void ||
                    valueType.kind == TypeInfo::Array) {
                    error("constant '" + cd->name +
                          "' has an invalid type");
                    break;
                }
                auto* c = llvm::cast<llvm::Constant>(val);
                if (!cd->type.empty()) {
                    TypeInfo declared;
                    std::string parseError;
                    if (!parseTypeInfo(cd->type, declared, parseError)) {
                        error(parseError);
                        break;
                    }
                    if (declared.kind == TypeInfo::Void) {
                        error("constant '" + cd->name +
                              "' cannot be of type void");
                        break;
                    }
                    c = convertConstantTyped(c, valueType, declared, cd->name);
                    if (!c) break;
                    valueType = declared;
                }
                declareConst(cd->name, c, valueType);
                break;
            }

            case NodeType::Assign: {
                auto* as = static_cast<const Assign*>(stmt);
                std::string name = as->target ? targetVarName(as->target.get())
                                              : as->name;
                if (!name.empty() && lookupConst(name)) {
                    error("cannot assign to constant '" + name + "'");
                    break;
                }

                TypeInfo targetType;
                llvm::Value* targetPtr = nullptr;
                if (as->target) {
                    targetPtr = compileLValue(as->target.get(), targetType);
                } else {
                    auto* alloca = lookupVar(as->name);
                    if (!alloca) {
                        error("unknown variable '" + as->name + "'");
                        break;
                    }
                    targetType = lookupVarType(as->name);
                    targetPtr = alloca;
                }
                if (!targetPtr) break;

                if (targetType.kind == TypeInfo::Array) {
                    error("cannot assign to array '" + name +
                          "' as a whole; assign one element instead");
                    break;
                }

                if (!as->target && targetType.kind == TypeInfo::Str &&
                    appendSafeVars.count(name) &&
                    as->value->type == NodeType::BinaryOp) {
                    auto* binary =
                        static_cast<const BinaryOp*>(as->value.get());
                    if (binary->op == "+" &&
                        binary->left->type == NodeType::Variable &&
                        static_cast<const Variable*>(binary->left.get())->name ==
                            name &&
                        !containsVariable(binary->right.get(), name)) {
                        const Symbol* symbol = lookupSymbol(name);
                        if (symbol && symbol->ownedFlag) {
                            ExprResult suffixResult =
                                compileExpr(binary->right.get());
                            if (!suffixResult.value) break;
                            if (suffixResult.type.kind != TypeInfo::Str) {
                                error("operator '+' cannot be applied to a "
                                      "string and a non-string value");
                                break;
                            }
                            emitSelfAppend(targetPtr, suffixResult.value,
                                           symbol->ownedFlag,
                                           symbol->stringCapacity);
                            break;
                        }
                    }
                }

                ExprResult assigned = compileExpr(as->value.get());
                auto* val = assigned.value;
                if (val) {
                    TypeInfo valueType = assigned.type;
                    bool valueFresh = assigned.fresh;
                    if (valueType.kind == TypeInfo::Void) {
                        error("cannot assign a void value to '" + name + "'");
                        break;
                    }
                    if (valueType.kind == TypeInfo::Array) {
                        error("cannot assign an array value to '" + name +
                              "'; assign one element instead");
                        break;
                    }
                    val = convertTyped(val, valueType, targetType, false,
                                       "assignment to '" + name + "'");
                    if (!val) break;
                    const Symbol* symbol = lookupSymbol(name);
                    bool trackedString = !as->target &&
                                         targetType.kind == TypeInfo::Str &&
                                         symbol && symbol->ownedFlag;
                    if (trackedString) {
                        auto* previous = builder->CreateLoad(
                            getInt8PtrTy(), targetPtr, "previous_string");
                        auto* previousOwned = builder->CreateLoad(
                            llvm::Type::getInt1Ty(context),
                            symbol->ownedFlag, "previous_owned");
                        auto* same = builder->CreateICmpEQ(
                            previous, val, "assign_same_pointer");
                        llvm::BasicBlock* sameBB = llvm::BasicBlock::Create(
                            context, "assign_same", currentFunction);
                        llvm::BasicBlock* differentBB = llvm::BasicBlock::Create(
                            context, "assign_different", currentFunction);
                        llvm::BasicBlock* continueBB = llvm::BasicBlock::Create(
                            context, "assign_continue", currentFunction);
                        builder->CreateCondBr(same, sameBB, differentBB);
                        builder->SetInsertPoint(differentBB);
                        emitFreeIfOwned(previous, previousOwned);
                        builder->CreateStore(
                            llvm::ConstantInt::getFalse(context),
                            symbol->ownedFlag);
                        builder->CreateStore(
                            llvm::ConstantInt::get(
                                llvm::Type::getInt64Ty(context), 0),
                            symbol->stringCapacity);
                        builder->CreateBr(continueBB);
                        builder->SetInsertPoint(sameBB);
                        builder->CreateBr(continueBB);
                        builder->SetInsertPoint(continueBB);
                    }
                    builder->CreateStore(val, targetPtr);
                    if (trackedString && valueFresh) {
                        builder->CreateStore(
                            llvm::ConstantInt::getTrue(context),
                            symbol->ownedFlag);
                    }
                }
                break;
            }

            case NodeType::PrintStmt: {
                auto* ps = static_cast<const PrintStmt*>(stmt);
                size_t n = ps->args.size();
                for (size_t i = 0; i < n; ++i) {
                    ExprResult argument = compileExpr(ps->args[i].get());
                    if (!argument.value) continue;
                    emitPrintValue(argument.value, argument.type);
                    if (i != n - 1) {
                        builder->CreateCall(module->getFunction("printf"),
                                            {getFormatString(" ")});
                    }
                }
                builder->CreateCall(module->getFunction("printf"),
                                    {getFormatString("\n")});
                break;
            }

            case NodeType::IfStmt: {
                auto* ifs = static_cast<const IfStmt*>(stmt);
                ExprResult condition = compileExpr(ifs->condition.get());
                if (!condition.value) break;
                llvm::Value* condBool = toBool(condition.value);
                if (!condBool) break;

                llvm::BasicBlock* thenBB = llvm::BasicBlock::Create(
                    context, "if_then", currentFunction);
                llvm::BasicBlock* endBB = llvm::BasicBlock::Create(
                    context, "if_end", currentFunction);
                llvm::BasicBlock* elseBB = nullptr;

                if (ifs->elseBlock) {
                    elseBB = llvm::BasicBlock::Create(context, "if_else", currentFunction);
                    builder->CreateCondBr(condBool, thenBB, elseBB);
                } else {
                    builder->CreateCondBr(condBool, thenBB, endBB);
                }

                builder->SetInsertPoint(thenBB);
                pushScope();
                if (auto* tn = static_cast<Block*>(ifs->thenBlock.get()))
                    for (auto& s : tn->statements) compileStmt(s.get());
                popScope();
                builder->CreateBr(endBB);

                if (elseBB) {
                    builder->SetInsertPoint(elseBB);
                    pushScope();
                    if (auto* en = static_cast<Block*>(ifs->elseBlock.get()))
                        for (auto& s : en->statements) compileStmt(s.get());
                    popScope();
                    builder->CreateBr(endBB);
                }

                builder->SetInsertPoint(endBB);
                break;
            }

            case NodeType::WhileStmt: {
                auto* ws = static_cast<const WhileStmt*>(stmt);
                llvm::BasicBlock* condBB = llvm::BasicBlock::Create(
                    context, "while_cond", currentFunction);
                llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(
                    context, "while_body", currentFunction);
                llvm::BasicBlock* endBB  = llvm::BasicBlock::Create(
                    context, "while_end", currentFunction);

                loopStack.push_back({condBB, endBB});
                builder->CreateBr(condBB);

                builder->SetInsertPoint(condBB);
                ExprResult condition = compileExpr(ws->condition.get());
                if (!condition.value) {
                    loopStack.pop_back();
                    break;
                }
                llvm::Value* condBool = toBool(condition.value);
                if (!condBool) {
                    loopStack.pop_back();
                    break;
                }
                if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(condBool)) {
                    builder->CreateBr(constant->isOne() ? bodyBB : endBB);
                } else {
                    builder->CreateCondBr(condBool, bodyBB, endBB);
                }

                builder->SetInsertPoint(bodyBB);
                pushScope();
                if (auto* bn = static_cast<Block*>(ws->body.get()))
                    for (auto& s : bn->statements) compileStmt(s.get());
                popScope();
                builder->CreateBr(condBB);

                builder->SetInsertPoint(endBB);
                loopStack.pop_back();
                break;
            }

            case NodeType::BreakStmt: {
                if (loopStack.empty()) {
                    error("'break' outside of loop");
                    break;
                }
                builder->CreateBr(loopStack.back().second);
                llvm::BasicBlock* dummy = llvm::BasicBlock::Create(
                    context, "break_dummy", currentFunction);
                builder->SetInsertPoint(dummy);
                break;
            }

            case NodeType::ContinueStmt: {
                if (loopStack.empty()) {
                    error("'continue' outside of loop");
                    break;
                }
                builder->CreateBr(loopStack.back().first);
                llvm::BasicBlock* dummy = llvm::BasicBlock::Create(
                    context, "continue_dummy", currentFunction);
                builder->SetInsertPoint(dummy);
                break;
            }

            case NodeType::Call: {
                compileExpr(stmt);
                break;
            }

            default:
                break;
        }
    }
};

std::string compileToLLVM(const Program& prog) {
    LLVMCodeGen cg;
    return cg.generate(prog);
}

} // namespace vastnova
