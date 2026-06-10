// mygit.cpp — a minimal, from-scratch reimplementation of Git plumbing.
//
// Everything here manipulates the on-disk `.git` directory the way real Git
// does, so the objects we produce are byte-for-byte compatible (identical
// SHA-1 hashes) with the genuine article.
//
// Dependencies: the C++17 standard library, zlib (compression) and OpenSSL's
// libcrypto (SHA-1). No Git library is used anywhere.
//
// Commands implemented:
//   init
//   hash-object [-w] <file>
//   cat-file -p <sha>
//   ls-tree [--name-only] <tree_sha>
//   write-tree
//   commit-tree <tree_sha> [-p <parent>] -m <message>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <openssl/evp.h>
#include <zlib.h>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------

// Abort with a message on the standard error stream.
[[noreturn]] static void die(const std::string& msg) {
    std::cerr << "fatal: " << msg << "\n";
    std::exit(1);
}

// Read an entire file into a std::string. We use std::string (not a C-string)
// precisely so embedded NUL bytes survive — Git objects are binary.
static std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) die("could not open file: " + path.string());
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    return data;
}

// Write a buffer of raw bytes to disk, creating parent directories as needed.
static void write_file(const fs::path& path, const std::string& data) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) die("could not write file: " + path.string());
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

// ---------------------------------------------------------------------------
// Hashing — SHA-1 via OpenSSL's EVP interface (non-deprecated in OpenSSL 3).
// ---------------------------------------------------------------------------

// Return the raw 20-byte SHA-1 digest of `data`.
static std::string sha1_raw(const std::string& data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) die("EVP_MD_CTX_new failed");
    if (EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, data.data(), data.size()) != 1 ||
        EVP_DigestFinal_ex(ctx, md, &md_len) != 1) {
        EVP_MD_CTX_free(ctx);
        die("SHA-1 computation failed");
    }
    EVP_MD_CTX_free(ctx);
    return std::string(reinterpret_cast<char*>(md), md_len);
}

// Convert raw bytes to a lowercase hex string.
static std::string to_hex(const std::string& raw) {
    static const char* digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(raw.size() * 2);
    for (unsigned char c : raw) {
        hex.push_back(digits[c >> 4]);
        hex.push_back(digits[c & 0x0f]);
    }
    return hex;
}

// Convert a hex string back into raw bytes.
static std::string from_hex(const std::string& hex) {
    if (hex.size() % 2 != 0) die("invalid hex string");
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        die("invalid hex digit");
    };
    std::string raw;
    raw.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2)
        raw.push_back(static_cast<char>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    return raw;
}

// Convenience: hex SHA-1 of a buffer.
static std::string sha1_hex(const std::string& data) {
    return to_hex(sha1_raw(data));
}

// ---------------------------------------------------------------------------
// zlib compression / decompression. Git stores every object zlib-deflated.
// ---------------------------------------------------------------------------

// Deflate a buffer using zlib's default compression level.
static std::string zlib_compress(const std::string& in) {
    uLongf bound = compressBound(static_cast<uLong>(in.size()));
    std::string out(bound, '\0');
    int ret = compress2(reinterpret_cast<Bytef*>(&out[0]), &bound,
                        reinterpret_cast<const Bytef*>(in.data()),
                        static_cast<uLong>(in.size()), Z_DEFAULT_COMPRESSION);
    if (ret != Z_OK) die("zlib compression failed");
    out.resize(bound);
    return out;
}

// Inflate a buffer. The uncompressed size is unknown up front, so we drive the
// streaming inflate API and grow the output as we go.
static std::string zlib_decompress(const std::string& in) {
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) die("inflateInit failed");
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());

    std::string out;
    char buf[32768];
    int ret;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            die("zlib decompression failed");
        }
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (ret != Z_STREAM_END);
    inflateEnd(&zs);
    return out;
}

// ---------------------------------------------------------------------------
// The content-addressable object store
// ---------------------------------------------------------------------------
//
// An object's on-disk content is:  "<type> <size>\0<payload>".
// Its name is the SHA-1 of that whole buffer, split as objects/<2>/<38>.
// The file on disk is the zlib-compressed form of the buffer.

// Map a 40-char hex SHA to its path under .git/objects.
static fs::path object_path(const std::string& sha) {
    if (sha.size() != 40) die("not a valid object name: " + sha);
    return fs::path(".git") / "objects" / sha.substr(0, 2) / sha.substr(2);
}

// Build the full "<type> <size>\0<payload>" buffer for an object.
static std::string make_object(const std::string& type, const std::string& payload) {
    std::string store = type;
    store.push_back(' ');
    store += std::to_string(payload.size());
    store.push_back('\0');
    store += payload;
    return store;
}

// Hash an object and, when `write` is set, deflate and persist it. Returns the
// 40-char hex name.
static std::string write_object(const std::string& type,
                                const std::string& payload, bool write) {
    std::string store = make_object(type, payload);
    std::string sha = sha1_hex(store);
    if (write) {
        fs::path path = object_path(sha);
        // Writing is idempotent; skip if the object already exists.
        if (!fs::exists(path)) write_file(path, zlib_compress(store));
    }
    return sha;
}

// Load an object from disk, returning its (type, payload) split at the header.
static std::pair<std::string, std::string> read_object(const std::string& sha) {
    fs::path path = object_path(sha);
    if (!fs::exists(path)) die("not a valid object name: " + sha);
    std::string store = zlib_decompress(read_file(path));

    // Header: "<type> <size>\0". Locate the space and the NUL terminator.
    size_t space = store.find(' ');
    size_t nul = store.find('\0', space);
    if (space == std::string::npos || nul == std::string::npos)
        die("malformed object header: " + sha);
    std::string type = store.substr(0, space);
    std::string payload = store.substr(nul + 1);
    return {type, payload};
}

// ---------------------------------------------------------------------------
// Tree parsing helpers
// ---------------------------------------------------------------------------
//
// A tree payload is a flat sequence of entries:
//     <ascii mode> <name>\0<20 raw SHA bytes>
// No separators between entries — you must walk by byte offset.

struct TreeEntry {
    std::string mode;   // e.g. "100644" or "40000"
    std::string name;
    std::string sha20;  // raw 20-byte SHA
};

static std::vector<TreeEntry> parse_tree(const std::string& payload) {
    std::vector<TreeEntry> entries;
    size_t pos = 0;
    while (pos < payload.size()) {
        size_t space = payload.find(' ', pos);
        size_t nul = payload.find('\0', space);
        if (space == std::string::npos || nul == std::string::npos)
            die("malformed tree entry");
        TreeEntry e;
        e.mode = payload.substr(pos, space - pos);
        e.name = payload.substr(space + 1, nul - (space + 1));
        e.sha20 = payload.substr(nul + 1, 20);  // raw, not hex
        entries.push_back(std::move(e));
        pos = nul + 1 + 20;
    }
    return entries;
}

// Git names a tree entry's type from its mode.
static std::string mode_to_type(const std::string& mode) {
    if (mode == "40000" || mode == "040000") return "tree";
    if (mode == "160000") return "commit";  // gitlink (submodule)
    return "blob";                          // 100644, 100755, 120000
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

static int cmd_init() {
    fs::create_directories(".git/objects");
    fs::create_directories(".git/refs/heads");
    fs::create_directories(".git/refs/tags");
    write_file(".git/HEAD", "ref: refs/heads/main\n");
    std::cout << "Initialized empty Git repository in "
              << (fs::current_path() / ".git").string() << "\n";
    return 0;
}

static int cmd_hash_object(int argc, char** argv) {
    bool write = false;
    std::string file;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-w") write = true;
        else file = a;
    }
    if (file.empty()) die("usage: hash-object [-w] <file>");

    std::string content = read_file(file);
    std::cout << write_object("blob", content, write) << "\n";
    return 0;
}

static int cmd_cat_file(int argc, char** argv) {
    // Only -p (pretty-print) is supported here.
    if (argc < 4 || std::string(argv[2]) != "-p")
        die("usage: cat-file -p <sha>");
    std::string sha = argv[3];

    auto [type, payload] = read_object(sha);
    if (type == "blob" || type == "commit") {
        // Raw bytes — write straight through so binary content is preserved.
        std::cout.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    } else if (type == "tree") {
        // Mirror real `git cat-file -p`: "<mode> <type> <hexsha>\t<name>",
        // with the mode left-padded to six digits (e.g. "040000").
        for (const auto& e : parse_tree(payload)) {
            std::string mode = e.mode;
            while (mode.size() < 6) mode = "0" + mode;
            std::cout << mode << " " << mode_to_type(e.mode) << " "
                      << to_hex(e.sha20) << "\t" << e.name << "\n";
        }
    } else {
        die("unknown object type: " + type);
    }
    return 0;
}

static int cmd_ls_tree(int argc, char** argv) {
    bool name_only = false;
    std::string sha;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--name-only") name_only = true;
        else sha = a;
    }
    if (sha.empty()) die("usage: ls-tree [--name-only] <tree_sha>");

    auto [type, payload] = read_object(sha);
    if (type != "tree") die("not a tree object: " + sha);

    for (const auto& e : parse_tree(payload)) {
        if (name_only) {
            std::cout << e.name << "\n";
        } else {
            // Git left-pads the mode to six digits in this listing.
            std::string mode = e.mode;
            while (mode.size() < 6) mode = "0" + mode;
            std::cout << mode << " " << mode_to_type(e.mode) << " "
                      << to_hex(e.sha20) << "\t" << e.name << "\n";
        }
    }
    return 0;
}

// Recursively build a tree object for `dir`, writing every blob and subtree it
// contains. Returns the raw 20-byte SHA of the tree (so it can be embedded in a
// parent tree without re-hex-decoding).
static std::string write_tree_recursive(const fs::path& dir) {
    std::vector<TreeEntry> entries;

    for (const auto& de : fs::directory_iterator(dir)) {
        std::string name = de.path().filename().string();
        if (name == ".git") continue;  // never version the repo's own metadata

        TreeEntry e;
        e.name = name;
        if (de.is_directory()) {
            e.mode = "40000";
            e.sha20 = write_tree_recursive(de.path());
        } else if (de.is_symlink()) {
            // Symlink: blob payload is the link target path; mode 120000.
            e.mode = "120000";
            std::string target = fs::read_symlink(de.path()).string();
            e.sha20 = from_hex(write_object("blob", target, true));
        } else if (de.is_regular_file()) {
            // Executable bit decides 100755 vs 100644, matching Git.
            auto perms = fs::status(de.path()).permissions();
            bool exec = (perms & fs::perms::owner_exec) != fs::perms::none;
            e.mode = exec ? "100755" : "100644";
            e.sha20 = from_hex(write_object("blob", read_file(de.path()), true));
        } else {
            continue;  // skip anything exotic (sockets, fifos, ...)
        }
        entries.push_back(std::move(e));
    }

    // Git orders entries by name, comparing a directory as though its name had
    // a trailing '/'. Replicating that exactly keeps our tree hashes identical.
    std::sort(entries.begin(), entries.end(),
              [](const TreeEntry& a, const TreeEntry& b) {
                  std::string an = a.name + (a.mode == "40000" ? "/" : "");
                  std::string bn = b.name + (b.mode == "40000" ? "/" : "");
                  return an < bn;
              });

    // Serialize: "<mode> <name>\0<raw 20-byte sha>" per entry, concatenated.
    std::string payload;
    for (const auto& e : entries) {
        payload += e.mode;
        payload.push_back(' ');
        payload += e.name;
        payload.push_back('\0');
        payload += e.sha20;
    }

    return from_hex(write_object("tree", payload, true));
}

static int cmd_write_tree() {
    std::string raw = write_tree_recursive(fs::current_path());
    std::cout << to_hex(raw) << "\n";
    return 0;
}

// Read an identity from the environment, falling back to a sane default.
static std::string env_or(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return v ? std::string(v) : fallback;
}

static int cmd_commit_tree(int argc, char** argv) {
    if (argc < 3) die("usage: commit-tree <tree_sha> [-p <parent>] -m <message>");
    std::string tree = argv[2];
    std::vector<std::string> parents;
    std::string message;

    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-p" && i + 1 < argc) parents.push_back(argv[++i]);
        else if (a == "-m" && i + 1 < argc) message = argv[++i];
        else die("unrecognized argument: " + a);
    }
    if (message.empty()) die("commit message (-m) is required");

    // Identity + timestamp lines, formatted exactly as Git writes them:
    //   "<name> <email> <unix-seconds> <±HHMM>"
    std::string name = env_or("GIT_AUTHOR_NAME", "mygit");
    std::string email = env_or("GIT_AUTHOR_EMAIL", "mygit@example.com");

    // Timestamp: honour GIT_AUTHOR_DATE ("<epoch> <±HHMM>") when present so a
    // commit can be reproduced byte-for-byte; otherwise use the current time.
    std::string when;
    if (const char* d = std::getenv("GIT_AUTHOR_DATE")) {
        when = d;  // expected already in "<unix-seconds> <±HHMM>" form
    } else {
        std::time_t now = std::time(nullptr);
        std::tm local = *std::localtime(&now);
        char tz[8];
        std::strftime(tz, sizeof(tz), "%z", &local);  // e.g. "+0530"
        when = std::to_string((long long)now) + " " + tz;
    }
    std::string who = name + " <" + email + "> " + when;

    // Assemble the commit payload.
    std::string payload;
    payload += "tree " + tree + "\n";
    for (const auto& p : parents) payload += "parent " + p + "\n";
    payload += "author " + who + "\n";
    payload += "committer " + who + "\n";
    payload += "\n";
    payload += message;
    if (message.empty() || message.back() != '\n') payload += "\n";

    std::cout << write_object("commit", payload, true) << "\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    // Unbuffered binary stdout behaviour: ensure we don't mangle newlines.
    if (argc < 2) {
        std::cerr << "usage: mygit <command> [<args>]\n"
                     "commands: init, hash-object, cat-file, ls-tree, "
                     "write-tree, commit-tree\n";
        return 1;
    }

    std::string cmd = argv[1];
    try {
        if (cmd == "init")             return cmd_init();
        if (cmd == "hash-object")      return cmd_hash_object(argc, argv);
        if (cmd == "cat-file")         return cmd_cat_file(argc, argv);
        if (cmd == "ls-tree")          return cmd_ls_tree(argc, argv);
        if (cmd == "write-tree")       return cmd_write_tree();
        if (cmd == "commit-tree")      return cmd_commit_tree(argc, argv);
        die("unknown command: " + cmd);
    } catch (const std::exception& e) {
        die(e.what());
    }
}
