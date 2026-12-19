#include "vastnova.h"
#include "CodeGen.h"
#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <filesystem>
#include <spawn.h>
#include <unistd.h>
#include <sys/wait.h>

extern char** environ;

static bool ends_with(const std::string& str, const std::string& suffix) {
    if (suffix.size() > str.size()) return false;
    return str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool ends_with(const std::string& str, const char* suffix) {
    return ends_with(str, std::string(suffix));
}

static std::string normalizePath(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path absolute = fs::absolute(path, ec);
    if (ec) return path;
    fs::path canonical = fs::weakly_canonical(absolute, ec);
    if (ec) return absolute.lexically_normal().string();
    return canonical.string();
}

static std::string findInPath(const std::string& name) {
    if (name.find('/') != std::string::npos)
        return access(name.c_str(), X_OK) == 0 ? name : "";
    const char* pathValue = std::getenv("PATH");
    if (!pathValue) return "";
    std::string path(pathValue);
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(':', start);
        std::string directory =
            end == std::string::npos ? path.substr(start)
                                     : path.substr(start, end - start);
        if (directory.empty()) directory = ".";
        std::string candidate = directory + "/" + name;
        if (access(candidate.c_str(), X_OK) == 0) return candidate;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}

static std::string findCCompiler() {
    if (const char* configured = std::getenv("VASTNOVA_CC"))
        if (*configured) return configured;
    const char* candidates[] = {"clang", "clang-18", "clang-17"};
    for (const char* candidate : candidates) {
        std::string found = findInPath(candidate);
        if (!found.empty()) return found;
    }
    return "clang";
}

static bool spawnProcess(const std::vector<std::string>& arguments) {
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    pid_t pid = 0;
    int result = posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(),
                              environ);
    if (result != 0) {
        std::cerr << "Error: cannot execute '" << arguments[0] << "': "
                  << std::strerror(result) << std::endl;
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            std::cerr << "Error: cannot wait for '" << arguments[0] << "'"
                      << std::endl;
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool writeTextFile(const std::string& path, const std::string& content) {
    std::ofstream out(path);
    if (!out) {
        std::cerr << "Error: Cannot write to '" << path << "'" << std::endl;
        return false;
    }
    out << content;
    return static_cast<bool>(out);
}

static bool createTempIRFile(std::string& path, const std::string& content) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path tempDirectory = fs::temp_directory_path(ec);
    if (ec) tempDirectory = "/tmp";
    std::string pattern = (tempDirectory / "vastnova-XXXXXX.ll").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    int fd = mkstemps(buffer.data(), 3);
    if (fd < 0) {
        std::cerr << "Error: Cannot create a temporary IR file" << std::endl;
        return false;
    }
    size_t written = 0;
    while (written < content.size()) {
        ssize_t count = ::write(fd, content.data() + written,
                                content.size() - written);
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            std::remove(buffer.data());
            std::cerr << "Error: Cannot write the temporary IR file"
                      << std::endl;
            return false;
        }
        written += static_cast<size_t>(count);
    }
    ::close(fd);
    path = buffer.data();
    return true;
}

int main(int argc, char* argv[]) {
    using namespace vastnova;

    if (argc < 2) {
        std::cerr << "Usage: vastnova <input.vn> [output] [--no-run]\n";
        std::cerr << "  <input.vn>  : VastNova source file\n";
        std::cerr << "  [output]    : optional executable name (with --no-run, the IR path)\n";
        std::cerr << "  [--no-run]  : only generate IR, do not compile to executable\n";
        std::cerr << "Set VASTNOVA_CC to choose the C compiler used for the generated IR.\n";
        return 1;
    }

    std::string inputFile = argv[1];
    std::string outputFile;
    bool run = true;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-run") {
            run = false;
        } else if (outputFile.empty()) {
            outputFile = arg;
        } else {
            std::cerr << "Unknown argument: " << arg << std::endl;
            return 1;
        }
    }

    std::ifstream in(inputFile);
    if (!in.is_open()) {
        std::cerr << "Error: Cannot open file '" << inputFile << "'" << std::endl;
        return 1;
    }
    std::string code((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    in.close();

    try {
        auto ast = parse(code, inputFile);
        if (!ast) {
            std::cerr << "Parsing failed." << std::endl;
            return 1;
        }
        std::string ir = compileToLLVM(*ast);

        if (!run) {
            if (outputFile.empty()) {
                outputFile = inputFile;
                if (ends_with(outputFile, ".vn"))
                    outputFile = outputFile.substr(0, outputFile.size() - 3) + ".ll";
                else
                    outputFile += ".ll";
            }
            if (normalizePath(outputFile) == normalizePath(inputFile)) {
                std::cerr << "Error: refusing to overwrite the source file '"
                          << inputFile << "'" << std::endl;
                return 1;
            }
            if (!writeTextFile(outputFile, ir)) return 1;
            std::cout << "Generated LLVM IR: " << outputFile << std::endl;
            std::cout << "Compilation stopped as requested (--no-run).\n";
            return 0;
        }

        if (outputFile.empty()) {
            outputFile = inputFile;
            if (ends_with(outputFile, ".vn"))
                outputFile = outputFile.substr(0, outputFile.size() - 3);
            else
                outputFile += ".out";
        }
        if (normalizePath(outputFile) == normalizePath(inputFile)) {
            std::cerr << "Error: refusing to overwrite the source file '"
                      << inputFile << "'" << std::endl;
            return 1;
        }

        std::string llFile;
        if (!createTempIRFile(llFile, ir)) return 1;

        std::string compiler = findCCompiler();
        std::vector<std::string> arguments = {
            compiler, llFile, "-o", outputFile
        };
        if (ir.find("quadmath") != std::string::npos)
            arguments.push_back("-lquadmath");

        bool compiled = spawnProcess(arguments);
        std::error_code cleanupError;
        std::filesystem::remove(llFile, cleanupError);
        if (!compiled) {
            std::cerr << "Error: clang compilation failed" << std::endl;
            return 1;
        }

        std::cout << "Executable created: " << outputFile << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
