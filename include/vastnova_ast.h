#ifndef VASTNOVA_AST_H
#define VASTNOVA_AST_H

#include <string>
#include <vector>
#include <memory>

namespace vastnova {

enum class NodeType {
    Program,
    FunctionDecl,
    ReturnStmt,
    VarDecl,
    ConstDecl,
    Assign,
    PrintStmt,
    IfStmt,
    WhileStmt,
    BreakStmt,
    ContinueStmt,
    Block,
    Number,
    StringLit,
    Variable,
    UnaryOp,
    BinaryOp,
    Call,
    ImportStmt,
    ArrayLiteral,
    IndexExpr
};

struct ASTNode {
    NodeType type;
    std::string file;
    int line = 0;
    int column = 0;
    ASTNode(NodeType t) : type(t) {}
    virtual ~ASTNode() = default;
};

struct Program : ASTNode {
    std::vector<std::unique_ptr<ASTNode>> statements;
    Program() : ASTNode(NodeType::Program) {}
};

struct Param {
    std::string name;
    std::string type;
};

struct FunctionDecl : ASTNode {
    std::string name;
    std::vector<Param> params;
    std::unique_ptr<ASTNode> body;
    std::string returnType;
    FunctionDecl() : ASTNode(NodeType::FunctionDecl) {}
};

struct ReturnStmt : ASTNode {
    std::unique_ptr<ASTNode> value;
    ReturnStmt() : ASTNode(NodeType::ReturnStmt) {}
};

struct VarDecl : ASTNode {
    std::string name;
    std::string type;
    std::unique_ptr<ASTNode> init;
    VarDecl() : ASTNode(NodeType::VarDecl) {}
};

struct ConstDecl : ASTNode {
    std::string name;
    std::string type;
    std::unique_ptr<ASTNode> init;
    ConstDecl() : ASTNode(NodeType::ConstDecl) {}
};

struct Assign : ASTNode {
    std::string name;
    std::unique_ptr<ASTNode> target;
    std::unique_ptr<ASTNode> value;
    Assign() : ASTNode(NodeType::Assign) {}
};

struct PrintStmt : ASTNode {
    std::vector<std::unique_ptr<ASTNode>> args;
    PrintStmt() : ASTNode(NodeType::PrintStmt) {}
};

struct IfStmt : ASTNode {
    std::unique_ptr<ASTNode> condition;
    std::unique_ptr<ASTNode> thenBlock;
    std::unique_ptr<ASTNode> elseBlock;
    IfStmt() : ASTNode(NodeType::IfStmt) {}
};

struct WhileStmt : ASTNode {
    std::unique_ptr<ASTNode> condition;
    std::unique_ptr<ASTNode> body;
    WhileStmt() : ASTNode(NodeType::WhileStmt) {}
};

struct BreakStmt : ASTNode {
    BreakStmt() : ASTNode(NodeType::BreakStmt) {}
};

struct ContinueStmt : ASTNode {
    ContinueStmt() : ASTNode(NodeType::ContinueStmt) {}
};

struct Block : ASTNode {
    std::vector<std::unique_ptr<ASTNode>> statements;
    Block() : ASTNode(NodeType::Block) {}
};

struct Number : ASTNode {
    std::string value;
    Number(const std::string& v) : ASTNode(NodeType::Number), value(v) {}
};

struct StringLiteral : ASTNode {
    std::string value;
    StringLiteral(const std::string& v) : ASTNode(NodeType::StringLit), value(v) {}
};

struct Variable : ASTNode {
    std::string name;
    Variable(const std::string& n) : ASTNode(NodeType::Variable), name(n) {}
};

struct UnaryOp : ASTNode {
    std::string op;
    std::unique_ptr<ASTNode> operand;
    UnaryOp(const std::string& o, std::unique_ptr<ASTNode> e)
        : ASTNode(NodeType::UnaryOp), op(o), operand(std::move(e)) {}
};

struct BinaryOp : ASTNode {
    std::string op;
    std::unique_ptr<ASTNode> left;
    std::unique_ptr<ASTNode> right;
    BinaryOp(const std::string& o, std::unique_ptr<ASTNode> l, std::unique_ptr<ASTNode> r)
        : ASTNode(NodeType::BinaryOp), op(o), left(std::move(l)), right(std::move(r)) {}
};

struct Call : ASTNode {
    std::string name;
    std::vector<std::unique_ptr<ASTNode>> args;
    Call(const std::string& n) : ASTNode(NodeType::Call), name(n) {}
};

struct ImportStmt : ASTNode {
    std::string path;
    ImportStmt() : ASTNode(NodeType::ImportStmt) {}
};

struct ArrayLiteral : ASTNode {
    std::vector<std::unique_ptr<ASTNode>> elements;
    ArrayLiteral() : ASTNode(NodeType::ArrayLiteral) {}
};

struct IndexExpr : ASTNode {
    std::unique_ptr<ASTNode> base;
    std::unique_ptr<ASTNode> index;
    IndexExpr(std::unique_ptr<ASTNode> b, std::unique_ptr<ASTNode> i)
        : ASTNode(NodeType::IndexExpr), base(std::move(b)), index(std::move(i)) {}
};

} // namespace vastnova

#endif
