#ifndef VASTNOVA_H
#define VASTNOVA_H

#include "vastnova_ast.h"
#include "vastnova_types.h"
#include <iostream>
#include <string>
#include <vector>
#include <cctype>
#include <stdexcept>
#include <sstream>
#include <fstream>
#include <set>
#include <filesystem>
#include <algorithm>

namespace vastnova {

struct Token {
    enum Type {
        Ident, Number, String, Keyword, Symbol, Eof
    };
    Type type;
    std::string value;
    int line = 1;
    int column = 1;
    Token(Type t, const std::string& v = "", int l = 1, int c = 1)
        : type(t), value(v), line(l), column(c) {}
};

static inline bool isExpressionStart(const Token& t) {
    if (t.type == Token::Number || t.type == Token::String || t.type == Token::Ident)
        return true;
    if (t.type == Token::Keyword) {
        if (t.value == "input" || t.value == "str" ||
            t.value == "int"   || t.value == "uint" || t.value == "float")
            return true;
    }
    if (t.type == Token::Symbol && (t.value == "(" || t.value == "-" || t.value == "["))
        return true;
    return false;
}
static inline bool isTypeKeyword(const std::string& s) {
    return isNumericTypeWord(s) || s == "str" || s == "void";
}

class Tokenizer {
    std::string src;
    std::string fileName;
    std::vector<size_t> lineStarts;

    void buildLineStarts() {
        lineStarts.push_back(0);
        for (size_t i = 0; i < src.size(); ++i) {
            if (src[i] == '\n') lineStarts.push_back(i + 1);
        }
    }

    std::pair<int, int> locate(size_t offset) const {
        auto it = std::upper_bound(lineStarts.begin(), lineStarts.end(), offset);
        size_t line = static_cast<size_t>(it - lineStarts.begin());
        size_t start = lineStarts[line - 1];
        return {static_cast<int>(line), static_cast<int>(offset - start + 1)};
    }

    [[noreturn]] void fail(size_t offset, const std::string& message) const {
        auto [line, column] = locate(offset);
        std::string location;
        if (!fileName.empty()) location += fileName + ":";
        location += std::to_string(line) + ":" + std::to_string(column) + ": ";
        throw std::runtime_error(location + message);
    }

public:
    Tokenizer(const std::string& s, const std::string& file = "")
        : src(s), fileName(file) {
        buildLineStarts();
    }
    std::vector<Token> tokenize() {
        std::vector<Token> tokens;
        auto add = [&](Token::Type type, std::string value, size_t start) {
            auto [line, column] = locate(start);
            tokens.emplace_back(type, value, line, column);
        };
        size_t i = 0;
        bool inMultiLineComment = false;
        size_t commentStart = 0;

        while (i < src.size()) {
            char c = src[i];

            if (inMultiLineComment) {
                if (c == '#' && i + 1 < src.size() && src[i+1] == '!') {
                    inMultiLineComment = false;
                    i += 2;
                } else {
                    i++;
                }
                continue;
            }

            if (c == '!' && i + 1 < src.size() && src[i+1] == '#') {
                inMultiLineComment = true;
                commentStart = i;
                i += 2;
                continue;
            }

            if (std::isspace(c)) {
                i++;
                continue;
            }

            if (c == '/' && i + 1 < src.size() && src[i+1] == '/') {
                while (i < src.size() && src[i] != '\n') i++;
                continue;
            }
            if (c == '#') {
                while (i < src.size() && src[i] != '\n') i++;
                continue;
            }

            if (std::isalpha(c) || c == '_') {
                size_t start = i;
                std::string ident;
                while (i < src.size() && (std::isalnum(src[i]) || src[i] == '_')) {
                    ident += src[i++];
                }
                if (ident == "var" || ident == "let" || ident == "if" || ident == "else" ||
                    ident == "while" || ident == "break" || ident == "continue" ||
                    ident == "import" || ident == "fn" || ident == "return" ||
                    ident == "print" ||
                    isNumericTypeWord(ident) ||
                    ident == "str" || ident == "void" ||
                    ident == "input" || ident == "int" || ident == "uint" ||
                    ident == "float") {
                    add(Token::Keyword, ident, start);
                } else {
                    add(Token::Ident, ident, start);
                }
                continue;
            }

            if (std::isdigit(c) || (c == '.' && i + 1 < src.size() && std::isdigit(src[i+1]))) {
                size_t start = i;
                std::string num;
                int dots = 0;
                while (i < src.size() && (std::isdigit(src[i]) || src[i] == '.')) {
                    if (src[i] == '.') ++dots;
                    num += src[i++];
                }
                if (dots > 1)
                    fail(start, "malformed numeric literal '" + num + "'");
                add(Token::Number, num, start);
                continue;
            }

            if (c == '"') {
                size_t start = i;
                std::string str;
                bool closed = false;
                i++;
                while (i < src.size()) {
                    if (src[i] == '"') {
                        closed = true;
                        i++;
                        break;
                    }
                    if (src[i] == '\\') {
                        if (i + 1 >= src.size()) break;
                        char esc = src[i + 1];
                        switch (esc) {
                            case 'n':  str += '\n'; i += 2; break;
                            case 't':  str += '\t'; i += 2; break;
                            case 'r':  str += '\r'; i += 2; break;
                            case '0':
                                fail(i, "NUL characters are not supported in string literals");
                            case '\\': str += '\\'; i += 2; break;
                            case '"':  str += '"';  i += 2; break;
                            default:
                                str += src[i++];
                                str += src[i++];
                                break;
                        }
                    } else {
                        if (src[i] == '\0')
                            fail(i, "NUL characters are not supported in string literals");
                        str += src[i++];
                    }
                }
                if (!closed) fail(start, "unterminated string literal");
                add(Token::String, str, start);
                continue;
            }

            if (c == '-' && i + 1 < src.size() && src[i+1] == '>') {
                add(Token::Symbol, "->", i);
                i += 2;
                continue;
            }
            if (c == '=' && i + 1 < src.size() && src[i+1] == '=') {
                add(Token::Symbol, "==", i);
                i += 2;
                continue;
            }
            if (c == '!' && i + 1 < src.size() && src[i+1] == '=') {
                add(Token::Symbol, "!=", i);
                i += 2;
                continue;
            }
            if (c == '>' && i + 1 < src.size() && src[i+1] == '=') {
                add(Token::Symbol, ">=", i);
                i += 2;
                continue;
            }
            if (c == '<' && i + 1 < src.size() && src[i+1] == '=') {
                add(Token::Symbol, "<=", i);
                i += 2;
                continue;
            }
            if (c == '&' && i + 1 < src.size() && src[i+1] == '&') {
                add(Token::Symbol, "&&", i);
                i += 2;
                continue;
            }
            if (c == '|' && i + 1 < src.size() && src[i+1] == '|') {
                add(Token::Symbol, "||", i);
                i += 2;
                continue;
            }
            if (c == '<' && i + 1 < src.size() && src[i+1] == '<')
                fail(i, "operator '<<' is not supported");
            if (c == '>' && i + 1 < src.size() && src[i+1] == '>')
                fail(i, "operator '>>' is not supported");
            if (c == '*' && i + 1 < src.size() && src[i+1] == '*')
                fail(i, "operator '**' is not supported");
            if (c == '+' && i + 1 < src.size() && src[i+1] == '+')
                fail(i, "operator '++' is not supported");
            if (c == '-' && i + 1 < src.size() && src[i+1] == '-')
                fail(i, "operator '--' is not supported");
            if (c == '!' && !(i + 1 < src.size() && src[i+1] == '#'))
                fail(i, "operator '!' is not supported; use '== 0'");
            if (c == '%' || c == '^' || c == '~' || c == '&' || c == '|')
                fail(i, std::string("operator '") + c + "' is not supported");
            if (c == ';')
                fail(i, "';' is not supported");
            if (c == '?')
                fail(i, "'?' is not supported");

            if (c == '+' || c == '-' || c == '*' || c == '/' || c == '(' || c == ')' ||
                c == '{' || c == '}' || c == '[' || c == ']' || c == ':' ||
                c == ',' || c == '.' || c == '<' || c == '>' || c == '=') {
                add(Token::Symbol, std::string(1, c), i);
                i++;
                continue;
            }

            fail(i, "Unexpected character: " + std::string(1, c));
        }

        if (inMultiLineComment)
            fail(commentStart, "unterminated block comment");
        add(Token::Eof, "", src.size());
        return tokens;
    }
};

class Parser {
    std::vector<Token> tokens;
    size_t idx = 0;
    std::string sourceFile;
    int nestingDepth = 0;

    Token current() const { return tokens[idx]; }
    void advance() { if (idx < tokens.size()) idx++; }
    [[noreturn]] void failAt(const Token& t, const std::string& msg) const {
        std::string location;
        if (!sourceFile.empty()) location += sourceFile + ":";
        location += std::to_string(t.line) + ":" + std::to_string(t.column) + ": ";
        throw std::runtime_error(location + msg);
    }
    [[noreturn]] void fail(const std::string& msg) const {
        failAt(current(), msg);
    }
    void locate(ASTNode* node, const Token& tok) const {
        if (!node) return;
        node->file = sourceFile;
        node->line = tok.line;
        node->column = tok.column;
    }
    void expect(Token::Type type, const std::string& msg) {
        if (current().type != type) fail(msg);
    }
    bool match(Token::Type type) {
        if (current().type == type) { advance(); return true; }
        return false;
    }
    bool matchSymbol(const std::string& sym) {
        if (current().type == Token::Symbol && current().value == sym) {
            advance();
            return true;
        }
        return false;
    }

    std::unique_ptr<ASTNode> parseExpression();
    std::unique_ptr<ASTNode> parseUnary();
    std::unique_ptr<ASTNode> parsePrimary();
    std::unique_ptr<ASTNode> parsePostfix();
    std::unique_ptr<ASTNode> parseIndexChain(std::unique_ptr<ASTNode> base);
    std::unique_ptr<ASTNode> parseArrayLiteral();
    std::unique_ptr<ASTNode> parseConversionCall(const std::string& name);
    std::string parseTypeName();
    std::unique_ptr<ASTNode> parseBinaryOp(int minPrec);
    std::unique_ptr<ASTNode> parseStatement();
    std::unique_ptr<Block> parseBlock();

public:
    Parser(const std::vector<Token>& t, const std::string& file = "")
        : tokens(t), sourceFile(file) {}
    std::unique_ptr<Program> parseProgram();
};

inline int getPrecedence(const std::string& op) {
    if (op == "||") return 0;
    if (op == "&&") return 1;
    if (op == "==" || op == "!=" || op == ">" || op == "<" || op == ">=" || op == "<=") return 2;
    if (op == "+" || op == "-") return 3;
    if (op == "*" || op == "/") return 4;
    return -1;
}

inline std::unique_ptr<ASTNode> Parser::parseArrayLiteral() {
    Token start = current();
    auto lit = std::make_unique<ArrayLiteral>();
    if (!matchSymbol("[")) fail("Expected '['");
    locate(lit.get(), start);
    if (!matchSymbol("]")) {
        while (true) {
            lit->elements.push_back(parseExpression());
            if (matchSymbol(",")) continue;
            if (matchSymbol("]")) break;
            fail("Expected ',' or ']' in array literal");
        }
    }
    return lit;
}

inline std::unique_ptr<ASTNode> Parser::parseIndexChain(std::unique_ptr<ASTNode> base) {
    while (matchSymbol("[")) {
        Token start = current();
        auto index = parseExpression();
        if (!matchSymbol("]")) fail("Expected ']' after index");
        auto chain = std::make_unique<IndexExpr>(std::move(base), std::move(index));
        locate(chain.get(), start);
        base = std::move(chain);
    }
    return base;
}

inline std::unique_ptr<ASTNode> Parser::parsePostfix() {
    auto expr = parsePrimary();
    if (current().type == Token::Symbol && current().value == "[")
        return parseIndexChain(std::move(expr));
    return expr;
}

inline std::string Parser::parseTypeName() {
    Token start = current();
    if (start.type != Token::Keyword || !isTypeKeyword(start.value))
        failAt(start, "Expected type");
    std::string typeName = start.value;
    advance();
    if (matchSymbol("[")) {
        if (typeName == "void")
            failAt(start, "Array element type cannot be void");
        if (current().type != Token::Number) {
            failAt(start, "Expected array length");
        }
        std::string len = current().value;
        for (char c : len) {
            if (!std::isdigit(c))
                failAt(start, "Array length must be a positive integer");
        }
        if (len == "0") failAt(start, "Array length must be greater than zero");
        advance();
        if (!matchSymbol("]"))
            failAt(start, "Expected ']' after array length");
        if (current().type == Token::Symbol && current().value == "[")
            failAt(start, "Nested arrays are not supported");
        typeName += "[" + len + "]";
    }
    TypeInfo info;
    std::string error;
    if (!parseTypeInfo(typeName, info, error)) failAt(start, error);
    return info.name();
}

inline std::unique_ptr<ASTNode> Parser::parseConversionCall(const std::string& name) {
    Token start = current();
    advance();
    if (!matchSymbol("(")) fail("Expected '(' after " + name);
    auto call = std::make_unique<Call>(name);
    locate(call.get(), start);
    if (matchSymbol(")")) {
        fail(name + " requires at least one argument");
    }
    call->args.push_back(parseExpression());
    if (matchSymbol(",")) {
        if (name == "str")
            fail("str() takes exactly one argument");
        if (current().type != Token::Number)
            fail("The width passed to " + name +
                                     "() must be an integer literal");
        std::string widthText = current().value;
        unsigned long long width = 0;
        for (char c : widthText) {
            if (!std::isdigit(static_cast<unsigned char>(c)))
                fail("The width passed to " + name +
                                         "() must be an integer literal");
            width = width * 10 + static_cast<unsigned>(c - '0');
            if (width > 1000000ull) width = 1000001ull;
        }
        if (name == "float") {
            if (width != 16 && width != 32 && width != 64 && width != 128)
                fail(
                    "float() width must be 16, 32, 64, or 128");
        } else {
            if (width == 0)
                fail(
                    "The integer width passed to " + name +
                    "() must be a positive integer");
            if (width > kMaxIntegerBits)
                fail(
                    "The integer width passed to " + name +
                    "() must be at most " + std::to_string(kMaxIntegerBits));
        }
        call->args.push_back(std::make_unique<Number>(widthText));
        advance();
    }
    if (!matchSymbol(")"))
        fail("Expected ')' after " + name + " arguments");
    return call;
}

inline std::unique_ptr<ASTNode> Parser::parsePrimary() {
    Token tok = current();
    if (tok.type == Token::Number) {
        auto num = std::make_unique<Number>(tok.value);
        locate(num.get(), tok);
        advance();
        return num;
    }
    if (tok.type == Token::String) {
        auto str = std::make_unique<StringLiteral>(tok.value);
        locate(str.get(), tok);
        advance();
        return str;
    }
    if (tok.type == Token::Symbol && tok.value == "[") {
        return parseArrayLiteral();
    }
    if (tok.type == Token::Ident) {
        std::string name = tok.value;
        advance();
        if (matchSymbol("(")) {
            auto call = std::make_unique<Call>(name);
            locate(call.get(), tok);
            if (!matchSymbol(")")) {
                while (true) {
                    call->args.push_back(parseExpression());
                    if (matchSymbol(",")) continue;
                    if (matchSymbol(")")) break;
                    fail("Expected ',' or ')' in call arguments");
                }
            }
            return call;
        }
        auto variable = std::make_unique<Variable>(name);
        locate(variable.get(), tok);
        return variable;
    }
    if (matchSymbol("(")) {
        auto expr = parseExpression();
        if (!matchSymbol(")")) fail("Expected ')'");
        return expr;
    }
    if (tok.type == Token::Keyword && tok.value == "input") {
        advance();
        if (!matchSymbol("(")) fail("Expected '(' after input");
        auto call = std::make_unique<Call>("input");
        locate(call.get(), tok);
        if (!matchSymbol(")")) {
            while (true) {
                call->args.push_back(parseExpression());
                if (matchSymbol(",")) continue;
                if (matchSymbol(")")) break;
                fail("Expected ',' or ')' in input arguments");
            }
        }
        return call;
    }
    if (tok.type == Token::Keyword &&
        (tok.value == "str" || tok.value == "int" ||
         tok.value == "uint" || tok.value == "float")) {
        return parseConversionCall(tok.value);
    }
    fail("Unexpected token in expression: " + tok.value);
}

inline std::unique_ptr<ASTNode> Parser::parseUnary() {
    if (current().type == Token::Symbol && current().value == "-") {
        Token start = current();
        advance();
        if (current().type == Token::Number) {
            Token number = current();
            auto literal = std::make_unique<Number>("-" + number.value);
            locate(literal.get(), number);
            locate(literal.get(), start);
            advance();
            return literal;
        }
        auto operand = parseUnary();
        auto node = std::make_unique<UnaryOp>("-", std::move(operand));
        locate(node.get(), start);
        return node;
    }
    return parsePostfix();
}

inline std::unique_ptr<ASTNode> Parser::parseBinaryOp(int minPrec) {
    auto left = parseUnary();
    while (true) {
        if (current().type != Token::Symbol) break;
        std::string op = current().value;
        int prec = getPrecedence(op);
        if (prec < minPrec) break;
        if (op == "&&" || op == "||" || op == "==" || op == "!=" || op == ">" || op == "<" ||
            op == ">=" || op == "<=" || op == "+" || op == "-" || op == "*" || op == "/") {
            Token start = current();
            advance();
            auto right = parseBinaryOp(prec + 1);
            auto node = std::make_unique<BinaryOp>(op, std::move(left), std::move(right));
            locate(node.get(), start);
            left = std::move(node);
        } else {
            break;
        }
    }
    return left;
}

inline std::unique_ptr<ASTNode> Parser::parseExpression() {
    return parseBinaryOp(0);
}

inline std::unique_ptr<Block> Parser::parseBlock() {
    Token start = current();
    if (!matchSymbol("{")) fail("Expected '{'");
    auto block = std::make_unique<Block>();
    locate(block.get(), start);
    ++nestingDepth;
    while (!(current().type == Token::Symbol && current().value == "}") && current().type != Token::Eof) {
        block->statements.push_back(parseStatement());
    }
    --nestingDepth;
    if (!matchSymbol("}")) fail("Expected '}'");
    return block;
}

inline std::unique_ptr<ASTNode> Parser::parseStatement() {
    Token tok = current();
    if (tok.type == Token::Keyword && tok.value == "import") {
        if (nestingDepth > 0)
            fail("imports can only appear at the top level");
        advance();
        if (current().type != Token::String) {
            fail("Expected string literal after 'import'");
        }
        auto imp = std::make_unique<ImportStmt>();
        locate(imp.get(), tok);
        imp->path = current().value;
        advance();
        return imp;
    }
    if (tok.type == Token::Keyword && tok.value == "fn") {
        if (nestingDepth > 0)
            fail("functions can only be declared at the top level");
        advance();
        if (current().type != Token::Ident)
            fail("Expected function name after 'fn'");
        auto fn = std::make_unique<FunctionDecl>();
        locate(fn.get(), tok);
        fn->name = current().value;
        advance();

        if (!matchSymbol("("))
            fail("Expected '(' after function name");
        if (!matchSymbol(")")) {
            while (true) {
                if (current().type != Token::Ident)
                    fail("Expected parameter name");
                Param p;
                p.name = current().value;
                advance();
                if (!matchSymbol(":"))
                    fail("Expected ':' after parameter name");
                p.type = parseTypeName();
                fn->params.push_back(p);
                if (matchSymbol(",")) continue;
                if (matchSymbol(")")) break;
                fail("Expected ',' or ')' in parameter list");
            }
        }

        fn->returnType = "void";
        if (matchSymbol("->")) {
            fn->returnType = parseTypeName();
        }

        fn->body = parseBlock();
        return fn;
    }
    if (tok.type == Token::Keyword && tok.value == "return") {
        advance();
        auto rs = std::make_unique<ReturnStmt>();
        locate(rs.get(), tok);
        if (isExpressionStart(current())) {
            rs->value = parseExpression();
        }
        return rs;
    }
    if (tok.type == Token::Keyword && tok.value == "var") {
        advance();
        if (current().type != Token::Ident) fail("Expected variable name after 'var'");
        std::string name = current().value;
        advance();
        auto varDecl = std::make_unique<VarDecl>();
        locate(varDecl.get(), tok);
        varDecl->name = name;
        if (matchSymbol(":")) {
            varDecl->type = parseTypeName();
        }
        if (matchSymbol("=")) {
            varDecl->init = parseExpression();
        }
        return varDecl;
    }
    if (tok.type == Token::Keyword && tok.value == "let") {
        advance();
        if (current().type != Token::Ident) fail("Expected variable name after 'let'");
        std::string name = current().value;
        advance();
        auto constDecl = std::make_unique<ConstDecl>();
        locate(constDecl.get(), tok);
        constDecl->name = name;
        if (matchSymbol(":")) {
            constDecl->type = parseTypeName();
        }
        if (!matchSymbol("=")) fail("Expected '=' after constant declaration");
        constDecl->init = parseExpression();
        return constDecl;
    }
    if (tok.type == Token::Keyword && tok.value == "if") {
        advance();
        auto ifStmt = std::make_unique<IfStmt>();
        locate(ifStmt.get(), tok);
        ifStmt->condition = parseExpression();
        ifStmt->thenBlock = parseBlock();
        if (current().type == Token::Keyword && current().value == "else") {
            advance();
            ifStmt->elseBlock = parseBlock();
        }
        return ifStmt;
    }
    if (tok.type == Token::Keyword && tok.value == "while") {
        advance();
        auto whileStmt = std::make_unique<WhileStmt>();
        locate(whileStmt.get(), tok);
        whileStmt->condition = parseExpression();
        whileStmt->body = parseBlock();
        return whileStmt;
    }
    if (tok.type == Token::Keyword && tok.value == "break") {
        advance();
        auto node = std::make_unique<BreakStmt>();
        locate(node.get(), tok);
        return node;
    }
    if (tok.type == Token::Keyword && tok.value == "continue") {
        advance();
        auto node = std::make_unique<ContinueStmt>();
        locate(node.get(), tok);
        return node;
    }
    if (tok.type == Token::Keyword && tok.value == "print") {
        advance();
        if (!matchSymbol("(")) fail("Expected '(' after print");
        auto printStmt = std::make_unique<PrintStmt>();
        locate(printStmt.get(), tok);
        if (!matchSymbol(")")) {
            while (true) {
                printStmt->args.push_back(parseExpression());
                if (matchSymbol(",")) continue;
                if (matchSymbol(")")) break;
                fail("Expected ',' or ')' in print arguments");
            }
        }
        return printStmt;
    }
    if (tok.type == Token::Ident) {
        std::string name = tok.value;
        advance();
        if (current().type == Token::Symbol && current().value == "[") {
            auto target = parseIndexChain(std::make_unique<Variable>(name));
            if (!matchSymbol("="))
                fail("Expected '=' after indexed assignment target");
            auto assign = std::make_unique<Assign>();
            locate(assign.get(), tok);
            assign->target = std::move(target);
            assign->value = parseExpression();
            return assign;
        }
        if (matchSymbol("=")) {
            auto assign = std::make_unique<Assign>();
            locate(assign.get(), tok);
            assign->name = name;
            assign->value = parseExpression();
            return assign;
        } else if (matchSymbol("(")) {
            auto call = std::make_unique<Call>(name);
            locate(call.get(), tok);
            if (!matchSymbol(")")) {
                while (true) {
                    call->args.push_back(parseExpression());
                    if (matchSymbol(",")) continue;
                    if (matchSymbol(")")) break;
                    fail("Expected ',' or ')' in call arguments");
                }
            }
            return call;
        } else {
            fail("Unexpected identifier in statement, maybe missing '=' or '('?");
        }
    }
    fail("Unexpected token in statement: " + tok.value);
}

inline std::unique_ptr<Program> Parser::parseProgram() {
    auto prog = std::make_unique<Program>();
    locate(prog.get(), current());
    while (current().type != Token::Eof) {
        prog->statements.push_back(parseStatement());
    }
    return prog;
}

inline std::string resolveImportPath(const std::string& importPath,
                                     const std::string& currentFile) {
    namespace fs = std::filesystem;

    auto normalize = [](const fs::path& path) {
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(fs::absolute(path), ec);
        if (ec) return fs::absolute(path).lexically_normal().string();
        return canonical.string();
    };

    if (!currentFile.empty()) {
        fs::path p = fs::path(currentFile).parent_path() / importPath;
        if (fs::exists(p)) return normalize(p);
    }

    if (fs::exists(importPath)) return normalize(importPath);

    throw std::runtime_error("Cannot find import file: " + importPath);
}

std::unique_ptr<Program> parse(const std::string& code,
                               const std::string& basePath,
                               std::set<std::string>& importedFiles);

inline void processImports(Program& prog,
                           const std::string& basePath,
                           std::set<std::string>& importedFiles) {
    std::vector<std::unique_ptr<ASTNode>> newStatements;

    for (auto& stmt : prog.statements) {
        if (stmt->type == NodeType::ImportStmt) {
            auto* imp = static_cast<ImportStmt*>(stmt.get());
            std::string resolved;
            try {
                resolved = resolveImportPath(imp->path, basePath);
            } catch (const std::exception& e) {
                std::string location;
                if (!imp->file.empty()) location += imp->file + ":";
                if (imp->line > 0)
                    location += std::to_string(imp->line) + ":" +
                                std::to_string(imp->column) + ": ";
                throw std::runtime_error(location + e.what());
            }

            if (importedFiles.count(resolved)) continue;
            importedFiles.insert(resolved);

            std::ifstream in(resolved);
            if (!in.is_open()) {
                std::string location;
                if (!imp->file.empty()) location += imp->file + ":";
                if (imp->line > 0)
                    location += std::to_string(imp->line) + ":" +
                                std::to_string(imp->column) + ": ";
                throw std::runtime_error(location +
                                         "Cannot open import file: " + resolved);
            }
            std::string code((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
            in.close();

            auto importedProg = parse(code, resolved, importedFiles);
            for (auto& s : importedProg->statements) {
                newStatements.push_back(std::move(s));
            }
        } else {
            newStatements.push_back(std::move(stmt));
        }
    }
    prog.statements = std::move(newStatements);
}

std::unique_ptr<Program> parse(const std::string& code,
                               const std::string& basePath,
                               std::set<std::string>& importedFiles) {
    Tokenizer tokenizer(code, basePath);
    auto tokens = tokenizer.tokenize();
    Parser parser(tokens, basePath);
    auto prog = parser.parseProgram();
    processImports(*prog, basePath, importedFiles);
    return prog;
}

inline std::unique_ptr<Program> parse(const std::string& code,
                                      const std::string& basePath = "") {
    std::set<std::string> imported;
    return parse(code, basePath, imported);
}

inline void printAST(const ASTNode* node, int indent = 0) {
    std::string prefix(indent * 2, ' ');
    switch (node->type) {
        case NodeType::Program: {
            auto p = static_cast<const Program*>(node);
            std::cout << prefix << "Program\n";
            for (auto& stmt : p->statements) printAST(stmt.get(), indent + 1);
            break;
        }
        case NodeType::FunctionDecl: {
            auto f = static_cast<const FunctionDecl*>(node);
            std::cout << prefix << "Function: " << f->name << "(";
            for (size_t i = 0; i < f->params.size(); ++i) {
                if (i > 0) std::cout << ", ";
                std::cout << f->params[i].name << " : " << f->params[i].type;
            }
            std::cout << ") -> " << f->returnType << "\n";
            printAST(f->body.get(), indent + 1);
            break;
        }
        case NodeType::ReturnStmt: {
            auto r = static_cast<const ReturnStmt*>(node);
            std::cout << prefix << "Return";
            if (r->value) {
                std::cout << ": ";
                printAST(r->value.get(), 0);
            }
            std::cout << "\n";
            break;
        }
        case NodeType::ImportStmt: {
            auto imp = static_cast<const ImportStmt*>(node);
            std::cout << prefix << "Import: \"" << imp->path << "\"\n";
            break;
        }
        case NodeType::VarDecl: {
            auto v = static_cast<const VarDecl*>(node);
            std::cout << prefix << "VarDecl: " << v->name;
            if (!v->type.empty()) std::cout << " : " << v->type;
            if (v->init) { std::cout << " = "; printAST(v->init.get(), 0); }
            std::cout << "\n";
            break;
        }
        case NodeType::ConstDecl: {
            auto c = static_cast<const ConstDecl*>(node);
            std::cout << prefix << "ConstDecl: " << c->name;
            if (!c->type.empty()) std::cout << " : " << c->type;
            std::cout << " = "; printAST(c->init.get(), 0);
            std::cout << "\n";
            break;
        }
        case NodeType::Assign: {
            auto a = static_cast<const Assign*>(node);
            if (a->target) {
                std::cout << prefix << "Assign: ";
                printAST(a->target.get(), 0);
            } else {
                std::cout << prefix << "Assign: " << a->name;
            }
            std::cout << " = ";
            printAST(a->value.get(), 0);
            std::cout << "\n";
            break;
        }
        case NodeType::ArrayLiteral: {
            auto a = static_cast<const ArrayLiteral*>(node);
            std::cout << prefix << "Array[";
            for (size_t i = 0; i < a->elements.size(); ++i) {
                if (i > 0) std::cout << ", ";
                printAST(a->elements[i].get(), 0);
            }
            std::cout << "]\n";
            break;
        }
        case NodeType::IndexExpr: {
            auto i = static_cast<const IndexExpr*>(node);
            std::cout << prefix << "Index:\n";
            printAST(i->base.get(), indent + 1);
            printAST(i->index.get(), indent + 1);
            break;
        }
        case NodeType::PrintStmt: {
            auto p = static_cast<const PrintStmt*>(node);
            std::cout << prefix << "Print: ";
            for (size_t i = 0; i < p->args.size(); ++i) {
                if (i > 0) std::cout << ", ";
                printAST(p->args[i].get(), 0);
            }
            std::cout << "\n";
            break;
        }
        case NodeType::IfStmt: {
            auto i = static_cast<const IfStmt*>(node);
            std::cout << prefix << "If condition: ";
            printAST(i->condition.get(), 0);
            std::cout << "\n" << prefix << "Then:\n";
            printAST(i->thenBlock.get(), indent + 1);
            if (i->elseBlock) {
                std::cout << prefix << "Else:\n";
                printAST(i->elseBlock.get(), indent + 1);
            }
            break;
        }
        case NodeType::WhileStmt: {
            auto w = static_cast<const WhileStmt*>(node);
            std::cout << prefix << "While condition: ";
            printAST(w->condition.get(), 0);
            std::cout << "\n" << prefix << "Body:\n";
            printAST(w->body.get(), indent + 1);
            break;
        }
        case NodeType::BreakStmt:
            std::cout << prefix << "Break\n";
            break;
        case NodeType::ContinueStmt:
            std::cout << prefix << "Continue\n";
            break;
        case NodeType::Block: {
            auto b = static_cast<const Block*>(node);
            std::cout << prefix << "Block:\n";
            for (auto& stmt : b->statements) printAST(stmt.get(), indent + 1);
            break;
        }
        case NodeType::Number: {
            auto n = static_cast<const Number*>(node);
            std::cout << prefix << "Number: " << n->value;
            break;
        }
        case NodeType::StringLit: {
            auto s = static_cast<const StringLiteral*>(node);
            std::cout << prefix << "String: \"" << s->value << "\"";
            break;
        }
        case NodeType::Variable: {
            auto v = static_cast<const Variable*>(node);
            std::cout << prefix << "Variable: " << v->name;
            break;
        }
        case NodeType::UnaryOp: {
            auto u = static_cast<const UnaryOp*>(node);
            std::cout << prefix << "UnaryOp(" << u->op << "):\n";
            printAST(u->operand.get(), indent + 1);
            break;
        }
        case NodeType::BinaryOp: {
            auto b = static_cast<const BinaryOp*>(node);
            std::cout << prefix << "BinaryOp(" << b->op << "):\n";
            printAST(b->left.get(), indent + 1);
            printAST(b->right.get(), indent + 1);
            break;
        }
        case NodeType::Call: {
            auto c = static_cast<const Call*>(node);
            std::cout << prefix << "Call: " << c->name << "(";
            for (size_t i = 0; i < c->args.size(); ++i) {
                if (i > 0) std::cout << ", ";
                printAST(c->args[i].get(), 0);
            }
            std::cout << ")";
            break;
        }
        default: break;
    }
}

} // namespace vastnova

#endif
