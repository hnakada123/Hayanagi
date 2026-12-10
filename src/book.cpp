#include "book.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace shogi {

namespace {

constexpr std::size_t kMaxBookFileBytes = 128U * 1024U * 1024U;
constexpr std::size_t kMaxBookLineBytes = 64U * 1024U;
constexpr std::size_t kMaxBookPositions = 2'000'000U;
constexpr std::size_t kMaxBookEntries = 8'000'000U;
constexpr std::size_t kMaxEntriesPerPosition = 1024U;
constexpr std::size_t kReadChunkBytes = 64U * 1024U;

// Book positions share a key across move orders; actual game history stays in Position.
std::string book_key(const std::string& sfen, int& ply) {
    std::istringstream in(sfen);
    std::string board, side, hand, extra;
    if (!(in >> board >> side >> hand >> ply) || ply < 1 || (in >> extra) ||
        (side != "b" && side != "w")) return {};
    return board + " " + side + " " + hand;
}

bool read_bounded_regular_file(const std::string& path, std::string& out) {
    out.clear();
#if !defined(_WIN32)
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::uint64_t>(st.st_size) > kMaxBookFileBytes) {
        ::close(fd);
        return false;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
    out.reserve(static_cast<std::size_t>(st.st_size));
    std::array<char, kReadChunkBytes> buf{};
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            out.clear();
            return false;
        }
        if (n == 0) break;
        const auto chunk = static_cast<std::size_t>(n);
        if (chunk > kMaxBookFileBytes - out.size()) {
            ::close(fd);
            out.clear();
            return false;
        }
        out.append(buf.data(), chunk);
    }
    ::close(fd);
    return true;
#else
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path fs_path(path);
    const fs::file_status st = fs::status(fs_path, ec);
    if (ec || !fs::is_regular_file(st)) {
        return false;
    }
    const auto sz = fs::file_size(fs_path, ec);
    if (ec || sz > kMaxBookFileBytes) {
        return false;
    }
    std::ifstream file(fs_path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    out.reserve(static_cast<std::size_t>(sz));
    std::array<char, kReadChunkBytes> buf{};
    while (file.read(buf.data(), static_cast<std::streamsize>(buf.size())) || file.gcount() > 0) {
        const auto chunk = static_cast<std::size_t>(file.gcount());
        if (chunk > kMaxBookFileBytes - out.size()) {
            out.clear();
            return false;
        }
        out.append(buf.data(), chunk);
    }
    if (file.bad()) {
        out.clear();
        return false;
    }
    return true;
#endif
}

}  // namespace

bool Book::load(const std::string& path) {
    entries_.clear();
    loaded_ = false;
    max_ply_ = 0;

    std::string content;
    if (!read_bounded_regular_file(path, content)) {
        return false;
    }

    std::string current_sfen;
    std::size_t total_entries = 0;
    std::size_t pos = 0;

    while (pos < content.size()) {
        const std::size_t nl = content.find('\n', pos);
        const std::size_t end = (nl == std::string::npos) ? content.size() : nl;
        const std::size_t len = end - pos;
        if (len > kMaxBookLineBytes) {
            entries_.clear();
            max_ply_ = 0;
            return false;
        }
        std::string line(content.data() + pos, len);
        pos = (nl == std::string::npos) ? content.size() : (nl + 1);

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("# HAYANAGI_MAX_PLY ", 0) == 0) {
            std::istringstream limit(line.substr(19));
            int value = 0;
            if (limit >> value && value > 0) max_ply_ = value;
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }

        if (line.rfind("sfen ", 0) == 0) {
            int ply = 0;
            current_sfen = book_key(line.substr(5), ply);
            continue;
        }

        if (current_sfen.empty()) {
            continue;
        }

        std::istringstream iss(line);
        BookEntry entry;
        if (!(iss >> entry.best_move >> entry.ponder_move >> entry.score >> entry.depth >>
              entry.count)) {
            continue;
        }

        auto it = entries_.find(current_sfen);
        if (it == entries_.end()) {
            if (entries_.size() >= kMaxBookPositions) {
                entries_.clear();
                max_ply_ = 0;
                return false;
            }
            it = entries_.emplace(current_sfen, std::vector<BookEntry>{}).first;
        }
        if (it->second.size() >= kMaxEntriesPerPosition) {
            continue;
        }
        if (++total_entries > kMaxBookEntries) {
            entries_.clear();
            max_ply_ = 0;
            return false;
        }
        it->second.push_back(entry);
    }

    loaded_ = true;
    return true;
}

const std::vector<BookEntry>* Book::lookup(const std::string& sfen) const {
    int ply = 0;
    const std::string key = book_key(sfen, ply);
    if (key.empty() || (max_ply_ > 0 && ply > max_ply_)) return nullptr;
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        return nullptr;
    }
    return &it->second;
}

}  // namespace shogi
