#ifndef OXYGEN_AUTH_STORE_HPP
#define OXYGEN_AUTH_STORE_HPP

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <termios.h>
#  include <unistd.h>
#endif

namespace oxygen {
namespace auth {

namespace fs = std::filesystem;

struct AccountRecord {
    std::string username;
    std::string salt_hex;
    std::string hash_hex;
    std::string google;
    std::string github;
    std::string apple;
};

inline std::string trim_copy(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

inline std::string to_lower_copy(const std::string &s) {
    std::string out = s;
    for (char &ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline bool is_valid_username(const std::string &username) {
    if (username.size() < 2 || username.size() > 32) return false;
    for (unsigned char ch : username) {
        if (!std::isalnum(ch) && ch != '_' && ch != '-') return false;
    }
    return true;
}

inline std::string normalize_provider(const std::string &raw) {
    std::string low = to_lower_copy(trim_copy(raw));
    if (low == "google" || low == "google.com") return "Google";
    if (low == "github" || low == "github.com") return "GitHub";
    if (low == "apple" || low == "apple.com") return "Apple";
    return "";
}

namespace detail {

inline uint32_t rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32U - n));
}

inline std::array<uint8_t, 32> sha256_bytes(const uint8_t *data, size_t len) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    std::vector<uint8_t> msg(data, data + len);
    uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64U) != 56U) msg.push_back(0x00u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffU));
    }

    for (size_t offset = 0; offset < msg.size(); offset += 64U) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            size_t j = offset + static_cast<size_t>(i) * 4U;
            w[i] = (static_cast<uint32_t>(msg[j]) << 24U) |
                   (static_cast<uint32_t>(msg[j + 1]) << 16U) |
                   (static_cast<uint32_t>(msg[j + 2]) << 8U) |
                   static_cast<uint32_t>(msg[j + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24U) & 0xffU);
        out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16U) & 0xffU);
        out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8U) & 0xffU);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xffU);
    }
    return out;
}

inline std::array<uint8_t, 32> hmac_sha256(const std::vector<uint8_t> &key, const std::vector<uint8_t> &data) {
    std::array<uint8_t, 64> k_pad{};
    if (key.size() > 64) {
        auto hashed = sha256_bytes(key.data(), key.size());
        std::copy(hashed.begin(), hashed.end(), k_pad.begin());
    } else {
        std::copy(key.begin(), key.end(), k_pad.begin());
    }

    std::vector<uint8_t> inner(64 + data.size());
    for (size_t i = 0; i < 64; ++i) inner[i] = k_pad[i] ^ 0x36U;
    std::copy(data.begin(), data.end(), inner.begin() + 64);
    auto inner_hash = sha256_bytes(inner.data(), inner.size());

    std::vector<uint8_t> outer(64 + 32);
    for (size_t i = 0; i < 64; ++i) outer[i] = k_pad[i] ^ 0x5cU;
    std::copy(inner_hash.begin(), inner_hash.end(), outer.begin() + 64);
    return sha256_bytes(outer.data(), outer.size());
}

inline std::string to_hex(const uint8_t *bytes, size_t len) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < len; ++i) {
        oss << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    }
    return oss.str();
}

inline std::vector<uint8_t> from_hex(const std::string &hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        unsigned int val = 0;
        std::istringstream iss(hex.substr(i, 2));
        if (iss >> std::hex >> val) out.push_back(static_cast<uint8_t>(val));
    }
    return out;
}

inline std::string pbkdf2_hash(const std::string &password, const std::vector<uint8_t> &salt) {
    std::vector<uint8_t> pw(password.begin(), password.end());
    std::vector<uint8_t> msg(salt.begin(), salt.end());
    msg.push_back(0); msg.push_back(0); msg.push_back(0); msg.push_back(1);
    auto u = hmac_sha256(pw, msg);
    auto acc = u;
    constexpr int kIterations = 10000;
    for (int i = 1; i < kIterations; ++i) {
        std::vector<uint8_t> u_vec(u.begin(), u.end());
        u = hmac_sha256(pw, u_vec);
        for (size_t b = 0; b < 32; ++b) acc[b] ^= u[b];
    }
    return to_hex(acc.data(), acc.size());
}

inline std::vector<uint8_t> random_salt(size_t n = 16) {
    std::vector<uint8_t> buf(n, 0);
#ifndef _WIN32
    std::ifstream urand("/dev/urandom", std::ios::binary);
    if (urand.is_open() && urand.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(n))) {
        return buf;
    }
#endif
    std::random_device rd;
    for (size_t i = 0; i < n; ++i) buf[i] = static_cast<uint8_t>(rd() & 0xffU);
    return buf;
}

inline bool constant_time_equals(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

inline fs::path accounts_dir(const std::string &home) {
    fs::path dir = fs::path(home) / "accounts";
    fs::create_directories(dir);
    return dir;
}

inline fs::path account_file_path(const std::string &home, const std::string &username) {
    return accounts_dir(home) / (to_lower_copy(username) + ".acct");
}

inline std::string sanitize_value(const std::string &v) {
    std::string out;
    out.reserve(v.size());
    for (char ch : v) {
        if (ch != '\n' && ch != '\r') out += ch;
    }
    return out;
}

inline bool write_record(const std::string &home, const AccountRecord &rec) {
    fs::path p = account_file_path(home, rec.username);
    std::ofstream out(p, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "username=" << sanitize_value(rec.username) << "\n"
        << "salt=" << sanitize_value(rec.salt_hex) << "\n"
        << "hash=" << sanitize_value(rec.hash_hex) << "\n"
        << "google=" << sanitize_value(rec.google) << "\n"
        << "github=" << sanitize_value(rec.github) << "\n"
        << "apple=" << sanitize_value(rec.apple) << "\n";
    out.close();
#ifndef _WIN32
    chmod(p.c_str(), 0600);
#endif
    return true;
}

} // namespace detail

inline std::string prompt_secret(const std::string &label) {
    std::cout << label << std::flush;
    std::string value;
#ifdef _WIN32
    HANDLE hStdin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    bool has_console = (hStdin != INVALID_HANDLE_VALUE && GetConsoleMode(hStdin, &mode));
    if (has_console) SetConsoleMode(hStdin, mode & (~ENABLE_ECHO_INPUT));
    std::getline(std::cin, value);
    if (has_console) {
        SetConsoleMode(hStdin, mode);
        std::cout << "\n";
    }
#else
    bool is_tty = isatty(STDIN_FILENO) != 0;
    struct termios oldt{}, newt{};
    if (is_tty && tcgetattr(STDIN_FILENO, &oldt) == 0) {
        newt = oldt;
        newt.c_lflag &= static_cast<tcflag_t>(~ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    }
    std::getline(std::cin, value);
    if (is_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        std::cout << "\n";
    }
#endif
    if (!value.empty() && value.back() == '\r') value.pop_back();
    return value;
}

inline bool account_exists(const std::string &home, const std::string &username) {
    if (!is_valid_username(username)) return false;
    return fs::exists(detail::account_file_path(home, username));
}

inline bool read_record(const std::string &home, const std::string &username, AccountRecord &out) {
    fs::path p = detail::account_file_path(home, username);
    std::ifstream in(p);
    if (!in.is_open()) return false;
    out = AccountRecord{};
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "username") out.username = v;
        else if (k == "salt") out.salt_hex = v;
        else if (k == "hash") out.hash_hex = v;
        else if (k == "google") out.google = v;
        else if (k == "github") out.github = v;
        else if (k == "apple") out.apple = v;
    }
    return !out.username.empty();
}

inline bool write_session(const std::string &home, const std::string &username) {
    fs::path p = fs::path(home) / "session.txt";
    std::ofstream out(p, std::ios::trunc);
    if (!out.is_open()) return false;
    out << detail::sanitize_value(username) << "\n";
    out.close();
#ifndef _WIN32
    chmod(p.c_str(), 0600);
#endif
    return true;
}

inline bool create_account(const std::string &home, const std::string &username, const std::string &password, std::string &err) {
    if (!is_valid_username(username)) {
        err = "Username must be 2-32 characters (letters, numbers, '_' or '-').";
        return false;
    }
    if (password.size() < 6) {
        err = "Password must be at least 6 characters long.";
        return false;
    }
    if (account_exists(home, username)) {
        err = "An Oxygen account with username '" + username + "' already exists.";
        return false;
    }
    auto salt = detail::random_salt(16);
    AccountRecord rec;
    rec.username = username;
    rec.salt_hex = detail::to_hex(salt.data(), salt.size());
    rec.hash_hex = detail::pbkdf2_hash(password, salt);
    if (!detail::write_record(home, rec)) {
        err = "Unable to write account record.";
        return false;
    }
    return true;
}

inline bool verify_password(const AccountRecord &rec, const std::string &password) {
    if (rec.salt_hex.empty() || rec.hash_hex.empty()) return false;
    auto salt = detail::from_hex(rec.salt_hex);
    if (salt.empty()) return false;
    std::string computed = detail::pbkdf2_hash(password, salt);
    return detail::constant_time_equals(computed, rec.hash_hex);
}

inline bool verify_login(const std::string &home, const std::string &username, const std::string &password, AccountRecord &out_rec, std::string &err) {
    if (!is_valid_username(username)) {
        err = "Invalid username format.";
        return false;
    }
    if (password.empty()) {
        err = "Password is required.";
        return false;
    }
    if (!read_record(home, username, out_rec)) {
        err = "Account '" + username + "' does not exist.";
        return false;
    }
    if (out_rec.hash_hex.empty()) {
        err = "This account was created via social sign-in. Set a password with --edit-account or sign in with your linked provider.";
        return false;
    }
    if (!verify_password(out_rec, password)) {
        err = "Incorrect password for account '" + username + "'.";
        return false;
    }
    return true;
}

inline bool find_by_provider(const std::string &home, const std::string &provider, const std::string &hint, AccountRecord &out_rec) {
    std::string norm = normalize_provider(provider);
    if (norm.empty()) return false;
    fs::path dir = detail::accounts_dir(home);
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".acct") continue;
        AccountRecord rec;
        std::string uname = entry.path().stem().string();
        if (!read_record(home, uname, rec)) continue;
        std::string linked;
        if (norm == "Google") linked = rec.google;
        else if (norm == "GitHub") linked = rec.github;
        else if (norm == "Apple") linked = rec.apple;
        if (linked.empty()) continue;
        if (hint.empty() || to_lower_copy(linked) == to_lower_copy(hint)) {
            out_rec = rec;
            return true;
        }
    }
    return false;
}

inline bool login_or_create_social(const std::string &home, const std::string &provider, const std::string &handle, const std::string &preferred_username, AccountRecord &out_rec, std::string &err) {
    std::string norm = normalize_provider(provider);
    if (norm.empty()) {
        err = "Provider must be Google, GitHub, or Apple.";
        return false;
    }
    if (find_by_provider(home, norm, handle, out_rec)) {
        return true;
    }
    std::string base = preferred_username;
    if (!is_valid_username(base)) {
        base = to_lower_copy(norm) + "_user";
    }
    std::string candidate = base;
    int suffix = 1;
    while (account_exists(home, candidate)) {
        candidate = base.substr(0, 26) + "_" + std::to_string(suffix++);
    }
    AccountRecord rec;
    rec.username = candidate;
    std::string linked_val = handle.empty() ? "linked" : handle;
    if (norm == "Google") rec.google = linked_val;
    else if (norm == "GitHub") rec.github = linked_val;
    else if (norm == "Apple") rec.apple = linked_val;
    if (!detail::write_record(home, rec)) {
        err = "Failed to save social account record.";
        return false;
    }
    out_rec = rec;
    return true;
}

inline bool edit_account(const std::string &home,
                         const std::string &current_username,
                         const std::string &current_password,
                         const std::string &new_username,
                         const std::string &new_password,
                         std::string &final_username,
                         std::string &err) {
    AccountRecord rec;
    if (!read_record(home, current_username, rec)) {
        err = "Current account '" + current_username + "' was not found.";
        return false;
    }
    if (!rec.hash_hex.empty() && !verify_password(rec, current_password)) {
        err = "Current password verification failed.";
        return false;
    }
    std::string target_username = trim_copy(new_username).empty() ? rec.username : trim_copy(new_username);
    if (!is_valid_username(target_username)) {
        err = "New username must be 2-32 characters (letters, numbers, '_' or '-').";
        return false;
    }
    bool rename = (to_lower_copy(target_username) != to_lower_copy(rec.username));
    if (rename && account_exists(home, target_username)) {
        err = "Username '" + target_username + "' is already taken.";
        return false;
    }
    if (!new_password.empty()) {
        if (new_password.size() < 6) {
            err = "New password must be at least 6 characters long.";
            return false;
        }
        auto salt = detail::random_salt(16);
        rec.salt_hex = detail::to_hex(salt.data(), salt.size());
        rec.hash_hex = detail::pbkdf2_hash(new_password, salt);
    }

    fs::path old_path = detail::account_file_path(home, rec.username);
    rec.username = target_username;
    if (!detail::write_record(home, rec)) {
        err = "Failed to save updated account.";
        return false;
    }
    if (rename && fs::exists(old_path)) {
        std::error_code ec;
        fs::remove(old_path, ec);
    }
    write_session(home, rec.username);
    final_username = rec.username;
    return true;
}

inline bool connect_provider(const std::string &home,
                             const std::string &username,
                             const std::string &provider,
                             const std::string &handle,
                             std::string &normalized_provider,
                             std::string &err) {
    normalized_provider = normalize_provider(provider);
    if (normalized_provider.empty()) {
        err = "Unsupported provider '" + provider + "'. Choose Google, GitHub, or Apple.";
        return false;
    }
    AccountRecord rec;
    if (!read_record(home, username, rec)) {
        err = "Account '" + username + "' record not found. Log in with --login first.";
        return false;
    }
    std::string label = trim_copy(handle).empty() ? "connected" : trim_copy(handle);
    if (normalized_provider == "Google") rec.google = label;
    else if (normalized_provider == "GitHub") rec.github = label;
    else if (normalized_provider == "Apple") rec.apple = label;

    if (!detail::write_record(home, rec)) {
        err = "Failed to save connected provider.";
        return false;
    }
    return true;
}

} // namespace auth
} // namespace oxygen

#endif
