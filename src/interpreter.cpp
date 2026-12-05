#include "interpreter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>

#ifdef _WIN32
#  include <io.h>
#  include <process.h>
#else
#  include <grp.h>
#  include <pwd.h>
#  include <sys/stat.h>
#  include <sys/utsname.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace oxygen {

static std::string trim(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

static std::string to_lower(const std::string &s) {
    std::string out = s;
    for (char &ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

static std::string to_upper(const std::string &s) {
    std::string out = s;
    for (char &ch : out) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return out;
}

static bool starts_with(const std::string &s, const std::string &prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

static bool ends_with(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool is_wrapped_in_quotes(const std::string &s) {
    if (s.size() < 2) return false;
    char q = s.front();
    if ((q != '"' && q != '\'') || s.back() != q) return false;
    bool escaped = false;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        if (escaped) {
            escaped = false;
            continue;
        }
        if (s[i] == '\\' && q == '"') {
            escaped = true;
            continue;
        }
        if (s[i] == q) {
            return false; // Closed early, e.g. "a" plus "b"
        }
    }
    return !escaped;
}

static std::string unescape_string(const std::string &inner, char quote_char) {
    if (quote_char == '\'') return inner;
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0; i < inner.size(); ++i) {
        if (inner[i] == '\\' && i + 1 < inner.size()) {
            char next = inner[i + 1];
            switch (next) {
                case 'n': out += '\n'; ++i; break;
                case 'r': out += '\r'; ++i; break;
                case 't': out += '\t'; ++i; break;
                case 'v': out += '\v'; ++i; break;
                case 'f': out += '\f'; ++i; break;
                case 'a': out += '\a'; ++i; break;
                case 'e': out += '\x1b'; ++i; break;
                case '\\': out += '\\'; ++i; break;
                case '"': out += '"'; ++i; break;
                case '0':
                    if (i + 3 < inner.size() && inner[i + 2] == '3' && inner[i + 3] == '3') {
                        out += '\x1b';
                        i += 3;
                    } else {
                        out += '\0';
                        ++i;
                    }
                    break;
                default:
                    out += next;
                    ++i;
                    break;
            }
        } else {
            out += inner[i];
        }
    }
    return out;
}

static bool has_balanced_outer_parens(const std::string &s) {
    if (s.size() < 2 || s.front() != '(' || s.back() != ')') return false;
    char in_quote = 0;
    int paren_depth = 0;
    int bracket_depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char ch = s[i];
        if (in_quote) {
            if (in_quote == '"' && ch == '\\' && i + 1 < s.size()) {
                ++i;
                continue;
            }
            if (ch == in_quote) in_quote = 0;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            in_quote = ch;
            continue;
        }
        if (ch == '(') paren_depth++;
        else if (ch == ')') {
            paren_depth--;
            if (paren_depth == 0 && i + 1 < s.size()) return false;
        } else if (ch == '[') bracket_depth++;
        else if (ch == ']' && bracket_depth > 0) bracket_depth--;
    }
    return paren_depth == 0 && bracket_depth == 0;
}

static size_t find_top_level(const std::string &expr, const std::string &token_lower) {
    std::string low = to_lower(expr);
    char in_quote = 0;
    int bracket_depth = 0;
    int paren_depth = 0;
    for (size_t i = 0; i + token_lower.size() <= low.size(); ++i) {
        char ch = expr[i];
        if (in_quote) {
            if (in_quote == '"' && ch == '\\') {
                ++i;
                continue;
            }
            if (ch == in_quote) {
                in_quote = 0;
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            in_quote = ch;
            continue;
        }
        if (ch == '(') {
            paren_depth++;
            continue;
        }
        if (ch == ')' && paren_depth > 0) {
            paren_depth--;
            continue;
        }
        if (ch == '[') {
            bracket_depth++;
            continue;
        }
        if (ch == ']' && bracket_depth > 0) {
            bracket_depth--;
            continue;
        }
        if (bracket_depth == 0 && paren_depth == 0 && low.compare(i, token_lower.size(), token_lower) == 0) {
            return i;
        }
    }
    return std::string::npos;
}

static std::vector<std::string> split_top_level_commas(const std::string &s) {
    std::vector<std::string> parts;
    std::string cur;
    char in_quote = 0;
    int bracket_depth = 0;
    int paren_depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char ch = s[i];
        if (in_quote) {
            cur += ch;
            if (in_quote == '"' && ch == '\\' && i + 1 < s.size()) {
                cur += s[++i];
                continue;
            }
            if (ch == in_quote) in_quote = 0;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            in_quote = ch;
            cur += ch;
            continue;
        }
        if (ch == '(') paren_depth++;
        else if (ch == ')' && paren_depth > 0) paren_depth--;
        else if (ch == '[') bracket_depth++;
        else if (ch == ']' && bracket_depth > 0) bracket_depth--;
        if (ch == ',' && bracket_depth == 0 && paren_depth == 0) {
            std::string t = trim(cur);
            if (!t.empty()) parts.push_back(t);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    std::string t = trim(cur);
    if (!t.empty()) parts.push_back(t);
    return parts;
}

static std::string replace_all(std::string str, const std::string &from, const std::string &to) {
    if (from.empty()) return str;
    size_t pos = 0;
    while ((pos = str.find(from, pos)) != std::string::npos) {
        str.replace(pos, from.length(), to);
        pos += to.length();
    }
    return str;
}

Value Value::from_number(double n) {
    Value v;
    v.kind = Kind::Number;
    v.number = n;
    return v;
}

Value Value::from_text(const std::string &t) {
    Value v;
    v.kind = Kind::Text;
    v.text = t;
    return v;
}

Value Value::from_boolean(bool b) {
    Value v;
    v.kind = Kind::Boolean;
    v.boolean = b;
    return v;
}

Value Value::from_list(const std::vector<Value> &items) {
    Value v;
    v.kind = Kind::List;
    v.list = items;
    return v;
}

std::string Value::to_string() const {
    switch (kind) {
        case Kind::None:
            return "";
        case Kind::Number: {
            if (std::floor(number) == number) {
                std::ostringstream oss;
                oss << static_cast<long long>(number);
                return oss.str();
            }
            std::ostringstream oss;
            oss << number;
            return oss.str();
        }
        case Kind::Text:
            return text;
        case Kind::Boolean:
            return boolean ? "true" : "false";
        case Kind::List: {
            std::string out = "[";
            for (size_t i = 0; i < list.size(); ++i) {
                if (i > 0) out += ", ";
                out += list[i].to_string();
            }
            out += "]";
            return out;
        }
    }
    return "";
}

double Value::to_number() const {
    switch (kind) {
        case Kind::Number:
            return number;
        case Kind::Boolean:
            return boolean ? 1.0 : 0.0;
        case Kind::Text:
            try {
                return std::stod(text);
            } catch (...) {
                return 0.0;
            }
        case Kind::List:
            return static_cast<double>(list.size());
        default:
            return 0.0;
    }
}

bool Value::is_truthy() const {
    switch (kind) {
        case Kind::Boolean:
            return boolean;
        case Kind::Number:
            return number != 0.0;
        case Kind::Text:
            return !text.empty();
        case Kind::List:
            return !list.empty();
        default:
            return false;
    }
}

Interpreter::Interpreter() {
    oxygen_runtime_init();
}

Interpreter::~Interpreter() {
    for (auto &t : all_threads_) {
        if (t && t->joinable()) {
            t->join();
        }
    }
    for (auto &kv : mutexes_) {
        oxygen_mutex_destroy(kv.second);
    }
    for (auto &kv : channels_) {
        oxygen_channel_destroy(kv.second);
    }
    oxygen_runtime_shutdown();
}

void Interpreter::set_base_dir(const std::string &dir) {
    base_dir_ = dir;
}

void Interpreter::set_script_args(const std::vector<std::string> &args) {
    script_args_ = args;
}

void Interpreter::set_output_sink(std::function<void(const std::string &)> sink) {
    output_sink_ = std::move(sink);
}

bool Interpreter::load_catalog(const std::string &catalog_path) {
    std::ifstream in(catalog_path);
    if (!in.is_open()) {
        return false;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string item;
        while (std::getline(ss, item, '\t')) {
            cols.push_back(item);
        }
        if (cols.size() >= 4) {
            CommandCatalogEntry entry;
            entry.name = cols[0];
            entry.category = cols[1];
            entry.syntax = cols[2];
            entry.description = cols[3];
            if (cols.size() >= 5) {
                entry.thread_safe = (cols[4] == "thread-safe" || cols[4] == "true");
            }
            catalog_[to_lower(entry.name)] = entry;
        }
    }
    return true;
}

size_t Interpreter::catalog_size() const {
    return catalog_.size();
}

void Interpreter::print_safe(const std::string &msg, bool newline, bool is_error) {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (output_sink_) {
        output_sink_(msg);
    } else if (is_error) {
        std::cerr << msg;
        if (newline) std::cerr << std::endl;
        else std::cerr << std::flush;
    } else {
        std::cout << msg;
        if (newline) std::cout << std::endl;
        else std::cout << std::flush;
    }
}

Value Interpreter::get_var(const std::string &name, Scope &local_scope) {
    std::string low = to_lower(name);
    if (low == "command line arguments") {
        std::vector<Value> items;
        for (const auto &a : script_args_) items.push_back(Value::from_text(a));
        return Value::from_list(items);
    }
    if (low == "number of arguments") {
        return Value::from_number(static_cast<double>(script_args_.size()));
    }
    if (low == "last exit code") {
        return Value::from_number(static_cast<double>(last_exit_code_));
    }
    if (low == "last task result") {
        return last_task_result_;
    }
    if (low == "operating system name") {
#ifdef _WIN32
        return Value::from_text("Windows");
#else
        struct utsname u;
        if (uname(&u) == 0) return Value::from_text(u.sysname);
        return Value::from_text(oxygen_detect_platform());
#endif
    }
    if (low == "machine architecture") {
#ifdef _WIN32
        return Value::from_text("x86_64");
#else
        struct utsname u;
        if (uname(&u) == 0) return Value::from_text(u.machine);
        return Value::from_text("unknown");
#endif
    }
    if (low == "current working directory") {
        std::error_code ec;
        return Value::from_text(fs::current_path(ec).string());
    }
    if (low == "current user id") {
#ifdef _WIN32
        return Value::from_number(1000);
#else
        return Value::from_number(static_cast<double>(geteuid()));
#endif
    }
    if (low == "current user name") {
#ifdef _WIN32
        const char *u = std::getenv("USERNAME");
        return Value::from_text(u ? u : "user");
#else
        struct passwd *pw = getpwuid(geteuid());
        if (pw && pw->pw_name) return Value::from_text(pw->pw_name);
        const char *u = std::getenv("USER");
        return Value::from_text(u ? u : "user");
#endif
    }
    if (low == "current group name") {
#ifdef _WIN32
        return Value::from_text("Users");
#else
        struct group *gr = getgrgid(getegid());
        if (gr && gr->gr_name) return Value::from_text(gr->gr_name);
        return Value::from_text("staff");
#endif
    }

    auto it = local_scope.vars.find(name);
    if (it != local_scope.vars.end()) {
        return it->second;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    auto git = globals_.find(name);
    if (git != globals_.end()) {
        return git->second;
    }
    return Value();
}

void Interpreter::set_var(const std::string &name, const Value &val, Scope &local_scope) {
    if (local_scope.vars.find(name) != local_scope.vars.end()) {
        local_scope.vars[name] = val;
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    globals_[name] = val;
}

Value Interpreter::invoke_task(const std::string &task_name, const std::vector<Value> &args) {
    TaskDefinition def;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto it = tasks_.find(task_name);
        if (it != tasks_.end()) {
            def = it->second;
            found = true;
        }
    }
    if (!found) {
        std::cerr << "Oxygen error: undefined task '" << task_name << "'" << std::endl;
        return Value();
    }
    Scope task_scope;
    for (size_t idx = 0; idx < def.parameter_names.size(); ++idx) {
        task_scope.vars[def.parameter_names[idx]] = idx < args.size() ? args[idx] : Value();
    }
    execute_block(def.body_lines, task_scope);
    last_task_result_ = task_scope.return_value;
    return task_scope.return_value;
}

Value Interpreter::evaluate_expr(const std::string &raw_expr, Scope &local_scope) {
    std::string expr = trim(raw_expr);
    while (has_balanced_outer_parens(expr)) {
        expr = trim(expr.substr(1, expr.size() - 2));
    }
    if (expr.empty()) return Value();

    if (is_wrapped_in_quotes(expr)) {
        return Value::from_text(unescape_string(expr.substr(1, expr.size() - 2), expr.front()));
    }

    std::string low = to_lower(expr);
    if (low == "true" || low == "yes") return Value::from_boolean(true);
    if (low == "false" || low == "no") return Value::from_boolean(false);

    if (expr.front() == '[' && expr.back() == ']') {
        std::vector<Value> items;
        std::string inner = expr.substr(1, expr.size() - 2);
        for (const auto &p : split_top_level_commas(inner)) {
            items.push_back(evaluate_expr(p, local_scope));
        }
        return Value::from_list(items);
    }

    // Quote-aware binary operators: plus / minus / times / divided by
    const std::vector<std::pair<std::string, int>> ops = {
        {" plus ", 1},
        {" minus ", 2},
        {" times ", 3},
        {" divided by ", 4},
        {" + ", 1},
        {" - ", 2},
        {" * ", 3},
        {" / ", 4}
    };
    for (const auto &op : ops) {
        size_t pos = find_top_level(expr, op.first);
        if (pos != std::string::npos) {
            Value lhs = evaluate_expr(expr.substr(0, pos), local_scope);
            Value rhs = evaluate_expr(expr.substr(pos + op.first.size()), local_scope);
            if (op.second == 1 && (lhs.kind == Value::Kind::Text || rhs.kind == Value::Kind::Text)) {
                return Value::from_text(lhs.to_string() + rhs.to_string());
            }
            double a = lhs.to_number();
            double b = rhs.to_number();
            switch (op.second) {
                case 1: return Value::from_number(a + b);
                case 2: return Value::from_number(a - b);
                case 3: return Value::from_number(a * b);
                case 4: return Value::from_number(b == 0.0 ? 0.0 : a / b);
            }
        }
    }

    if (starts_with(low, "result of task ")) {
        std::string rest = trim(expr.substr(15));
        size_t wp = find_top_level(rest, " with ");
        std::string tname = (wp != std::string::npos) ? trim(rest.substr(0, wp)) : rest;
        std::vector<Value> args;
        if (wp != std::string::npos) {
            for (const auto &a : split_top_level_commas(rest.substr(wp + 6))) {
                args.push_back(evaluate_expr(a, local_scope));
            }
        }
        return invoke_task(tname, args);
    }

    if (starts_with(low, "environment variable ")) {
        std::string name = trim(evaluate_expr(expr.substr(21), local_scope).to_string());
        const char *val = std::getenv(name.c_str());
        return Value::from_text(val ? std::string(val) : "");
    }

    if (starts_with(low, "contents of file ")) {
        std::string path = evaluate_expr(expr.substr(17), local_scope).to_string();
        std::ifstream in(path);
        if (!in.is_open()) return Value::from_text("");
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string s = ss.str();
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        return Value::from_text(s);
    }

    if (starts_with(low, "parent directory of ")) {
        std::string path = evaluate_expr(expr.substr(20), local_scope).to_string();
        fs::path p(path);
        std::string parent = p.parent_path().string();
        return Value::from_text(parent.empty() ? "/" : parent);
    }

    if (starts_with(low, "file permissions of ")) {
        std::string path = evaluate_expr(expr.substr(20), local_scope).to_string();
#ifdef _WIN32
        return Value::from_text("755");
#else
        struct stat st;
        if (stat(path.c_str(), &st) == 0) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%o", static_cast<unsigned int>(st.st_mode & 0777));
            return Value::from_text(buf);
        }
        return Value::from_text("");
#endif
    }

    if (starts_with(low, "file owner of ")) {
        std::string path = evaluate_expr(expr.substr(14), local_scope).to_string();
#ifdef _WIN32
        return Value::from_number(1000);
#else
        struct stat st;
        if (stat(path.c_str(), &st) == 0) return Value::from_number(static_cast<double>(st.st_uid));
        return Value::from_number(-1);
#endif
    }

    if (starts_with(low, "file group of ")) {
        std::string path = evaluate_expr(expr.substr(14), local_scope).to_string();
#ifdef _WIN32
        return Value::from_number(1000);
#else
        struct stat st;
        if (stat(path.c_str(), &st) == 0) return Value::from_number(static_cast<double>(st.st_gid));
        return Value::from_number(-1);
#endif
    }

    if (starts_with(low, "lowercase of ")) {
        return Value::from_text(to_lower(evaluate_expr(expr.substr(13), local_scope).to_string()));
    }

    if (starts_with(low, "uppercase of ")) {
        return Value::from_text(to_upper(evaluate_expr(expr.substr(13), local_scope).to_string()));
    }

    if (starts_with(low, "trimmed ")) {
        return Value::from_text(trim(evaluate_expr(expr.substr(8), local_scope).to_string()));
    }

    if (starts_with(low, "replace ")) {
        std::string rest = expr.substr(8);
        size_t wpos = find_top_level(rest, " with ");
        size_t ipos = (wpos != std::string::npos) ? find_top_level(rest.substr(wpos + 6), " in ") : std::string::npos;
        if (wpos != std::string::npos && ipos != std::string::npos) {
            std::string old_s = evaluate_expr(rest.substr(0, wpos), local_scope).to_string();
            std::string new_s = evaluate_expr(rest.substr(wpos + 6, ipos), local_scope).to_string();
            std::string target = evaluate_expr(rest.substr(wpos + 6 + ipos + 4), local_scope).to_string();
            return Value::from_text(replace_all(target, old_s, new_s));
        }
    }

    if (starts_with(low, "remove prefix ")) {
        std::string rest = expr.substr(14);
        size_t fpos = find_top_level(rest, " from ");
        if (fpos != std::string::npos) {
            std::string pref = evaluate_expr(rest.substr(0, fpos), local_scope).to_string();
            std::string target = evaluate_expr(rest.substr(fpos + 6), local_scope).to_string();
            if (!pref.empty() && starts_with(target, pref)) {
                return Value::from_text(target.substr(pref.size()));
            }
            return Value::from_text(target);
        }
    }

    if (starts_with(low, "remove suffix ")) {
        std::string rest = expr.substr(14);
        size_t fpos = find_top_level(rest, " from ");
        if (fpos != std::string::npos) {
            std::string suff = evaluate_expr(rest.substr(0, fpos), local_scope).to_string();
            std::string target = evaluate_expr(rest.substr(fpos + 6), local_scope).to_string();
            if (!suff.empty() && ends_with(target, suff)) {
                return Value::from_text(target.substr(0, target.size() - suff.size()));
            }
            return Value::from_text(target);
        }
    }

    if (starts_with(low, "split ")) {
        std::string rest = expr.substr(6);
        size_t bpos = find_top_level(rest, " by ");
        if (bpos != std::string::npos) {
            std::string target = evaluate_expr(rest.substr(0, bpos), local_scope).to_string();
            std::string delim = evaluate_expr(rest.substr(bpos + 4), local_scope).to_string();
            std::vector<Value> items;
            if (delim.empty()) {
                items.push_back(Value::from_text(target));
            } else {
                size_t start = 0;
                size_t found = 0;
                while ((found = target.find(delim, start)) != std::string::npos) {
                    items.push_back(Value::from_text(target.substr(start, found - start)));
                    start = found + delim.size();
                }
                items.push_back(Value::from_text(target.substr(start)));
            }
            return Value::from_list(items);
        }
    }

    if (starts_with(low, "join ")) {
        std::string rest = expr.substr(5);
        size_t wpos = find_top_level(rest, " with ");
        if (wpos != std::string::npos) {
            Value list_v = evaluate_expr(rest.substr(0, wpos), local_scope);
            std::string sep = evaluate_expr(rest.substr(wpos + 6), local_scope).to_string();
            std::string out;
            for (size_t i = 0; i < list_v.list.size(); ++i) {
                if (i > 0) out += sep;
                out += list_v.list[i].to_string();
            }
            return Value::from_text(out);
        }
    }

    if (starts_with(low, "item ")) {
        std::string rest = expr.substr(5);
        size_t opos = find_top_level(rest, " of ");
        if (opos != std::string::npos) {
            size_t idx = static_cast<size_t>(std::max(0.0, evaluate_expr(rest.substr(0, opos), local_scope).to_number()));
            Value list_v = evaluate_expr(rest.substr(opos + 4), local_scope);
            if (idx < list_v.list.size()) return list_v.list[idx];
            return Value::from_text("");
        }
    }

    if (starts_with(low, "argument ")) {
        size_t idx = static_cast<size_t>(std::max(0.0, evaluate_expr(expr.substr(9), local_scope).to_number()));
        if (idx < script_args_.size()) return Value::from_text(script_args_[idx]);
        return Value::from_text("");
    }

    if (starts_with(low, "value of ")) {
        std::string var_name = trim(expr.substr(9));
        return get_var(var_name, local_scope);
    }

    if (starts_with(low, "length of ")) {
        Value v = evaluate_expr(expr.substr(10), local_scope);
        if (v.kind == Value::Kind::List) return Value::from_number(static_cast<double>(v.list.size()));
        return Value::from_number(static_cast<double>(v.to_string().size()));
    }

    // Check number literal
    char *endptr = nullptr;
    double num = std::strtod(expr.c_str(), &endptr);
    if (endptr != expr.c_str() && trim(endptr).empty()) {
        return Value::from_number(num);
    }

    // Variable or built-in lookup
    Value found = get_var(expr, local_scope);
    if (found.kind != Value::Kind::None) {
        return found;
    }

    return Value::from_text("");
}

bool Interpreter::evaluate_condition(const std::string &raw_cond, Scope &local_scope) {
    std::string cond = trim(raw_cond);
    while (has_balanced_outer_parens(cond)) {
        cond = trim(cond.substr(1, cond.size() - 2));
    }
    std::string low = to_lower(cond);

    // Logical OR / AND / NOT
    size_t or_pos = find_top_level(cond, " or ");
    if (or_pos != std::string::npos) {
        return evaluate_condition(cond.substr(0, or_pos), local_scope) ||
               evaluate_condition(cond.substr(or_pos + 4), local_scope);
    }
    size_t and_pos = find_top_level(cond, " and ");
    if (and_pos != std::string::npos) {
        return evaluate_condition(cond.substr(0, and_pos), local_scope) &&
               evaluate_condition(cond.substr(and_pos + 5), local_scope);
    }
    if (starts_with(low, "not ")) {
        return !evaluate_condition(cond.substr(4), local_scope);
    }

    // Terminal / Environment / Filesystem checks
    if (low == "standard input is a terminal") {
#ifdef _WIN32
        return _isatty(0) != 0;
#else
        return isatty(STDIN_FILENO) != 0;
#endif
    }
    if (low == "standard output is a terminal") {
#ifdef _WIN32
        return _isatty(1) != 0;
#else
        return isatty(STDOUT_FILENO) != 0;
#endif
    }

    if (starts_with(low, "environment variable ") && ends_with(low, " is set")) {
        std::string name_expr = cond.substr(21, cond.size() - 21 - 7);
        std::string name = evaluate_expr(name_expr, local_scope).to_string();
        if (name.empty()) name = trim(name_expr);
        return std::getenv(name.c_str()) != nullptr;
    }
    if (starts_with(low, "environment variable ") && ends_with(low, " is not set")) {
        std::string name_expr = cond.substr(21, cond.size() - 21 - 11);
        std::string name = evaluate_expr(name_expr, local_scope).to_string();
        if (name.empty()) name = trim(name_expr);
        return std::getenv(name.c_str()) == nullptr;
    }

    if (starts_with(low, "file ") && ends_with(low, " exists")) {
        std::string p = evaluate_expr(cond.substr(5, cond.size() - 5 - 7), local_scope).to_string();
        std::error_code ec;
        return fs::is_regular_file(p, ec);
    }
    if (starts_with(low, "directory ") && ends_with(low, " exists")) {
        std::string p = evaluate_expr(cond.substr(10, cond.size() - 10 - 7), local_scope).to_string();
        std::error_code ec;
        return fs::is_directory(p, ec);
    }
    if (starts_with(low, "path ") && ends_with(low, " exists")) {
        std::string p = evaluate_expr(cond.substr(5, cond.size() - 5 - 7), local_scope).to_string();
        std::error_code ec;
        return fs::exists(p, ec);
    }
    if (starts_with(low, "path ") && ends_with(low, " is executable")) {
        std::string p = evaluate_expr(cond.substr(5, cond.size() - 5 - 14), local_scope).to_string();
#ifdef _WIN32
        return fs::exists(p);
#else
        return access(p.c_str(), X_OK) == 0;
#endif
    }
    if (starts_with(low, "path ") && ends_with(low, " is writable")) {
        std::string p = evaluate_expr(cond.substr(5, cond.size() - 5 - 12), local_scope).to_string();
#ifdef _WIN32
        return fs::exists(p);
#else
        return access(p.c_str(), W_OK) == 0;
#endif
    }
    if (starts_with(low, "path ") && ends_with(low, " is readable")) {
        std::string p = evaluate_expr(cond.substr(5, cond.size() - 5 - 12), local_scope).to_string();
#ifdef _WIN32
        return fs::exists(p);
#else
        return access(p.c_str(), R_OK) == 0;
#endif
    }

    if (ends_with(low, " is empty")) {
        Value v = evaluate_expr(cond.substr(0, cond.size() - 9), local_scope);
        if (v.kind == Value::Kind::List) return v.list.empty();
        return v.to_string().empty();
    }
    if (ends_with(low, " is not empty")) {
        Value v = evaluate_expr(cond.substr(0, cond.size() - 13), local_scope);
        if (v.kind == Value::Kind::List) return !v.list.empty();
        return !v.to_string().empty();
    }

    const std::vector<std::pair<std::string, int>> comps = {
        {" is greater than or equal to ", 5},
        {" is less than or equal to ", 6},
        {" is not equal to ", 2},
        {" is greater than ", 3},
        {" is less than ", 4},
        {" is equal to ", 1},
        {" is at least ", 5},
        {" is at most ", 6},
        {" starts with ", 8},
        {" ends with ", 9},
        {" matches regex ", 10},
        {" contains ", 7},
        {" equals ", 1},
        {" != ", 2},
        {" == ", 1},
        {" >= ", 5},
        {" <= ", 6},
        {" > ", 3},
        {" < ", 4}
    };

    for (const auto &c : comps) {
        size_t pos = find_top_level(cond, c.first);
        if (pos != std::string::npos) {
            Value lhs = evaluate_expr(cond.substr(0, pos), local_scope);
            Value rhs = evaluate_expr(cond.substr(pos + c.first.size()), local_scope);
            switch (c.second) {
                case 1:
                    if (lhs.kind == Value::Kind::Number && rhs.kind == Value::Kind::Number) {
                        return lhs.number == rhs.number;
                    }
                    return lhs.to_string() == rhs.to_string();
                case 2:
                    if (lhs.kind == Value::Kind::Number && rhs.kind == Value::Kind::Number) {
                        return lhs.number != rhs.number;
                    }
                    return lhs.to_string() != rhs.to_string();
                case 3:
                    return lhs.to_number() > rhs.to_number();
                case 4:
                    return lhs.to_number() < rhs.to_number();
                case 5:
                    return lhs.to_number() >= rhs.to_number();
                case 6:
                    return lhs.to_number() <= rhs.to_number();
                case 7:
                    return lhs.to_string().find(rhs.to_string()) != std::string::npos;
                case 8:
                    return starts_with(lhs.to_string(), rhs.to_string());
                case 9:
                    return ends_with(lhs.to_string(), rhs.to_string());
                case 10:
                    try {
                        std::regex re(rhs.to_string());
                        return std::regex_search(lhs.to_string(), re);
                    } catch (...) {
                        return false;
                    }
            }
        }
    }

    return evaluate_expr(cond, local_scope).is_truthy();
}

int Interpreter::execute_script(const std::string &source) {
    exit_requested_ = false;
    exit_code_ = 0;

    std::vector<std::string> lines;
    std::istringstream iss(source);
    std::string line;
    while (std::getline(iss, line)) {
        lines.push_back(line);
    }
    Scope root_scope;
    int rc = execute_block(lines, root_scope);
    std::vector<std::shared_ptr<std::thread>> pending;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pending = all_threads_;
        all_threads_.clear();
    }
    for (auto &t : pending) {
        if (t && t->joinable()) {
            t->join();
        }
    }
    return exit_requested_ ? exit_code_ : rc;
}

int Interpreter::execute_command(const std::string &command_line) {
    return execute_script(command_line);
}

int Interpreter::execute_block(const std::vector<std::string> &lines, Scope &local_scope) {
    for (size_t i = 0; i < lines.size(); ++i) {
        if (exit_requested_ || local_scope.has_returned) {
            return exit_code_;
        }

        std::string raw = trim(lines[i]);
        if (raw.empty() || starts_with(raw, "note:") || starts_with(raw, "#") || starts_with(raw, "//")) {
            continue;
        }

        std::string low = to_lower(raw);

        // Multi-line text block: set text <var> to multiline block ... end text
        if ((starts_with(low, "set text ") || starts_with(low, "set ")) && ends_with(low, " to multiline block")) {
            std::string rest = starts_with(low, "set text ") ? raw.substr(9) : raw.substr(4);
            size_t tpos = to_lower(rest).find(" to multiline block");
            std::string var_name = trim(rest.substr(0, tpos));
            std::ostringstream block_text;
            ++i;
            bool first = true;
            while (i < lines.size()) {
                std::string bl = lines[i];
                if (to_lower(trim(bl)) == "end text") break;
                if (!first) block_text << "\n";
                block_text << bl;
                first = false;
                ++i;
            }
            set_var(var_name, Value::from_text(block_text.str()), local_scope);
            continue;
        }

        // Task definition: define task <name> [with parameter[s] <p1>, <p2>]
        if (starts_with(low, "define task ")) {
            std::string rest = trim(raw.substr(12));
            std::string task_name = rest;
            std::vector<std::string> param_names;
            size_t wps = to_lower(rest).find(" with parameters ");
            size_t wp = to_lower(rest).find(" with parameter ");
            if (wps != std::string::npos) {
                task_name = trim(rest.substr(0, wps));
                param_names = split_top_level_commas(rest.substr(wps + 17));
            } else if (wp != std::string::npos) {
                task_name = trim(rest.substr(0, wp));
                param_names = split_top_level_commas(rest.substr(wp + 16));
            }
            TaskDefinition def;
            def.name = task_name;
            def.parameter_names = param_names;
            int depth = 1;
            ++i;
            while (i < lines.size()) {
                std::string bl = trim(lines[i]);
                std::string blow = to_lower(bl);
                if (starts_with(blow, "define task ")) depth++;
                if (blow == "end task") {
                    depth--;
                    if (depth == 0) break;
                }
                def.body_lines.push_back(bl);
                ++i;
            }
            std::lock_guard<std::mutex> lock(state_mutex_);
            tasks_[task_name] = def;
            continue;
        }

        // Conditional block: if <cond> then
        if (starts_with(low, "if ") && low.size() > 8 && low.substr(low.size() - 5) == " then") {
            std::string cond_str = raw.substr(3, raw.size() - 8);
            std::vector<std::string> then_lines;
            std::vector<std::string> else_lines;
            bool in_else = false;
            int depth = 1;
            ++i;
            while (i < lines.size()) {
                std::string bl = trim(lines[i]);
                std::string blow = to_lower(bl);
                if (starts_with(blow, "if ") && blow.size() > 8 && blow.substr(blow.size() - 5) == " then") {
                    depth++;
                } else if (blow == "end if") {
                    depth--;
                    if (depth == 0) break;
                } else if (depth == 1 && (blow == "otherwise" || blow == "else")) {
                    in_else = true;
                    ++i;
                    continue;
                }
                if (in_else) else_lines.push_back(bl);
                else then_lines.push_back(bl);
                ++i;
            }
            if (evaluate_condition(cond_str, local_scope)) {
                execute_block(then_lines, local_scope);
            } else if (!else_lines.empty()) {
                execute_block(else_lines, local_scope);
            }
            continue;
        }

        // Repeat loop: repeat <n> times
        if (starts_with(low, "repeat ") && low.size() > 13 && low.substr(low.size() - 6) == " times") {
            std::string count_expr = raw.substr(7, raw.size() - 13);
            int count = static_cast<int>(evaluate_expr(count_expr, local_scope).to_number());
            std::vector<std::string> body;
            int depth = 1;
            ++i;
            while (i < lines.size()) {
                std::string bl = trim(lines[i]);
                std::string blow = to_lower(bl);
                if (starts_with(blow, "repeat ") && blow.size() > 13 && blow.substr(blow.size() - 6) == " times") {
                    depth++;
                } else if (blow == "end repeat") {
                    depth--;
                    if (depth == 0) break;
                }
                body.push_back(bl);
                ++i;
            }
            for (int iter = 0; iter < count; ++iter) {
                if (exit_requested_ || local_scope.has_returned) break;
                local_scope.vars["iteration"] = Value::from_number(iter + 1);
                execute_block(body, local_scope);
            }
            continue;
        }

        // While loop: while <cond> do
        if (starts_with(low, "while ") && low.size() > 9 && low.substr(low.size() - 3) == " do") {
            std::string cond_str = raw.substr(6, raw.size() - 9);
            std::vector<std::string> body;
            int depth = 1;
            ++i;
            while (i < lines.size()) {
                std::string bl = trim(lines[i]);
                std::string blow = to_lower(bl);
                if (starts_with(blow, "while ") && blow.size() > 9 && blow.substr(blow.size() - 3) == " do") {
                    depth++;
                } else if (blow == "end while") {
                    depth--;
                    if (depth == 0) break;
                }
                body.push_back(bl);
                ++i;
            }
            int safety = 0;
            while (!exit_requested_ && !local_scope.has_returned &&
                   evaluate_condition(cond_str, local_scope) && safety < 100000) {
                execute_block(body, local_scope);
                safety++;
            }
            continue;
        }

        // For each loop: for each <item> in <list> do
        if (starts_with(low, "for each ") && low.size() > 12 && low.substr(low.size() - 3) == " do") {
            std::string middle = raw.substr(9, raw.size() - 12);
            size_t in_pos = find_top_level(middle, " in ");
            std::string item_var = "item";
            std::string list_expr = "[]";
            if (in_pos != std::string::npos) {
                item_var = trim(middle.substr(0, in_pos));
                list_expr = trim(middle.substr(in_pos + 4));
            }
            std::vector<std::string> body;
            int depth = 1;
            ++i;
            while (i < lines.size()) {
                std::string bl = trim(lines[i]);
                std::string blow = to_lower(bl);
                if (starts_with(blow, "for each ") && blow.size() > 12 && blow.substr(blow.size() - 3) == " do") {
                    depth++;
                } else if (blow == "end for") {
                    depth--;
                    if (depth == 0) break;
                }
                body.push_back(bl);
                ++i;
            }
            Value list_val = evaluate_expr(list_expr, local_scope);
            for (const Value &elem : list_val.list) {
                if (exit_requested_ || local_scope.has_returned) break;
                local_scope.vars[item_var] = elem;
                execute_block(body, local_scope);
            }
            continue;
        }

        int rc = execute_single(raw, local_scope);
        if (rc != 0 || exit_requested_ || local_scope.has_returned) return rc;
    }
    return 0;
}

int Interpreter::execute_single(const std::string &raw, Scope &local_scope) {
    std::string low = to_lower(raw);

    if (starts_with(low, "use module ")) {
        std::string mod = trim(raw.substr(11));
        std::lock_guard<std::mutex> lock(state_mutex_);
        loaded_modules_.push_back(mod);
        return 0;
    }

    if (low == "return" || starts_with(low, "return ")) {
        local_scope.has_returned = true;
        if (low.size() > 7) {
            local_scope.return_value = evaluate_expr(raw.substr(7), local_scope);
        }
        return 0;
    }

    if (starts_with(low, "exit with code ")) {
        exit_code_ = static_cast<int>(evaluate_expr(raw.substr(15), local_scope).to_number());
        exit_requested_ = true;
        return exit_code_;
    }

    if (starts_with(low, "print error ")) {
        Value v = evaluate_expr(raw.substr(12), local_scope);
        print_safe(v.to_string(), true, true);
        return 0;
    }

    if (starts_with(low, "print without newline ")) {
        Value v = evaluate_expr(raw.substr(22), local_scope);
        print_safe(v.to_string(), false, false);
        return 0;
    }

    if (starts_with(low, "print text ")) {
        Value v = evaluate_expr(raw.substr(11), local_scope);
        print_safe(v.to_string(), true, false);
        return 0;
    }

    if (starts_with(low, "print value of ")) {
        std::string var_name = trim(raw.substr(15));
        print_safe(get_var(var_name, local_scope).to_string(), true, false);
        return 0;
    }

    if (starts_with(low, "print ")) {
        Value v = evaluate_expr(raw.substr(6), local_scope);
        print_safe(v.to_string(), true, false);
        return 0;
    }

    if (starts_with(low, "set environment variable ")) {
        std::string rest = raw.substr(25);
        size_t to_pos = find_top_level(rest, " to ");
        if (to_pos != std::string::npos) {
            std::string env_name = trim(rest.substr(0, to_pos));
            std::string env_val = evaluate_expr(rest.substr(to_pos + 4), local_scope).to_string();
#ifdef _WIN32
            _putenv_s(env_name.c_str(), env_val.c_str());
#else
            setenv(env_name.c_str(), env_val.c_str(), 1);
#endif
        }
        return 0;
    }

    if (starts_with(low, "unset environment variable ")) {
        std::string env_name = trim(raw.substr(27));
#ifndef _WIN32
        unsetenv(env_name.c_str());
#else
        _putenv_s(env_name.c_str(), "");
#endif
        return 0;
    }

    if (starts_with(low, "change directory to ")) {
        std::string dir = evaluate_expr(raw.substr(20), local_scope).to_string();
        std::error_code ec;
        fs::current_path(dir, ec);
        last_exit_code_ = ec ? 1 : 0;
        return 0;
    }

    if (starts_with(low, "set file creation mask to ")) {
        std::string mask_str = evaluate_expr(raw.substr(26), local_scope).to_string();
#ifndef _WIN32
        try {
            mode_t mask_val = static_cast<mode_t>(std::stoul(mask_str, nullptr, 8));
            umask(mask_val);
        } catch (...) {
        }
#else
        (void)mask_str;
#endif
        return 0;
    }

    if (starts_with(low, "run system command ")) {
        std::string rest = raw.substr(19);
        size_t cap_pos = find_top_level(rest, " capturing output into ");
        if (cap_pos != std::string::npos) {
            std::string cmd = evaluate_expr(rest.substr(0, cap_pos), local_scope).to_string();
            std::string target_var = trim(rest.substr(cap_pos + 23));
            std::string captured;
#ifdef _WIN32
            FILE *pipe = _popen(cmd.c_str(), "r");
#else
            FILE *pipe = popen(cmd.c_str(), "r");
#endif
            if (pipe) {
                char buf[1024];
                while (fgets(buf, sizeof(buf), pipe) != nullptr) {
                    captured += buf;
                }
#ifdef _WIN32
                last_exit_code_ = _pclose(pipe);
#else
                int st = pclose(pipe);
                last_exit_code_ = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
#endif
            } else {
                last_exit_code_ = 1;
            }
            while (!captured.empty() && (captured.back() == '\n' || captured.back() == '\r')) {
                captured.pop_back();
            }
            set_var(target_var, Value::from_text(captured), local_scope);
            return 0;
        }

        bool quiet = false;
        if (ends_with(to_lower(rest), " quietly")) {
            quiet = true;
            rest = rest.substr(0, rest.size() - 8);
        }
        std::string cmd = evaluate_expr(rest, local_scope).to_string();
        if (quiet) {
#ifdef _WIN32
            cmd += " >NUL 2>&1";
#else
            cmd += " >/dev/null 2>&1";
#endif
        }
        int st = std::system(cmd.c_str());
#ifdef _WIN32
        last_exit_code_ = st;
#else
        last_exit_code_ = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
#endif
        return 0;
    }

    if (starts_with(low, "read line into ") || starts_with(low, "read character into ")) {
        bool single_char = starts_with(low, "read character into ");
        std::string var_name = trim(raw.substr(single_char ? 20 : 15));
        std::string line;
        if (single_char) {
            char ch = 0;
            if (std::cin.get(ch)) line = std::string(1, ch);
        } else {
            std::getline(std::cin, line);
        }
        set_var(var_name, Value::from_text(line), local_scope);
        return 0;
    }

    if (starts_with(low, "set local ")) {
        std::string rest = raw.substr(10);
        size_t to_pos = find_top_level(rest, " to ");
        if (to_pos != std::string::npos) {
            std::string var_name = trim(rest.substr(0, to_pos));
            Value val = evaluate_expr(rest.substr(to_pos + 4), local_scope);
            local_scope.vars[var_name] = val;
        }
        return 0;
    }

    if (starts_with(low, "set number ") || starts_with(low, "set text ") ||
        starts_with(low, "set boolean ") || starts_with(low, "set list ") ||
        starts_with(low, "set ")) {
        std::string rest = raw;
        if (starts_with(low, "set number ")) rest = raw.substr(11);
        else if (starts_with(low, "set text ")) rest = raw.substr(9);
        else if (starts_with(low, "set boolean ")) rest = raw.substr(12);
        else if (starts_with(low, "set list ")) rest = raw.substr(9);
        else rest = raw.substr(4);

        size_t to_pos = find_top_level(rest, " to ");
        if (to_pos != std::string::npos) {
            std::string var_name = trim(rest.substr(0, to_pos));
            Value val = evaluate_expr(rest.substr(to_pos + 4), local_scope);
            set_var(var_name, val, local_scope);
        }
        return 0;
    }

    if (starts_with(low, "append ") && find_top_level(raw, " to list ") != std::string::npos) {
        size_t tpos = find_top_level(raw, " to list ");
        Value item = evaluate_expr(raw.substr(7, tpos - 7), local_scope);
        std::string list_name = trim(raw.substr(tpos + 9));
        Value cur = get_var(list_name, local_scope);
        if (cur.kind != Value::Kind::List) cur = Value::from_list({});
        cur.list.push_back(item);
        set_var(list_name, cur, local_scope);
        return 0;
    }

    if (starts_with(low, "remove first item from list ")) {
        std::string list_name = trim(raw.substr(28));
        Value cur = get_var(list_name, local_scope);
        if (cur.kind == Value::Kind::List && !cur.list.empty()) {
            cur.list.erase(cur.list.begin());
            set_var(list_name, cur, local_scope);
        }
        return 0;
    }

    if (starts_with(low, "add ")) {
        std::string rest = raw.substr(4);
        size_t to_pos = find_top_level(rest, " to ");
        if (to_pos != std::string::npos) {
            double delta = evaluate_expr(rest.substr(0, to_pos), local_scope).to_number();
            std::string var_name = trim(rest.substr(to_pos + 4));
            Value cur = get_var(var_name, local_scope);
            set_var(var_name, Value::from_number(cur.to_number() + delta), local_scope);
        }
        return 0;
    }

    if (starts_with(low, "subtract ")) {
        std::string rest = raw.substr(9);
        size_t from_pos = find_top_level(rest, " from ");
        if (from_pos != std::string::npos) {
            double delta = evaluate_expr(rest.substr(0, from_pos), local_scope).to_number();
            std::string var_name = trim(rest.substr(from_pos + 6));
            Value cur = get_var(var_name, local_scope);
            set_var(var_name, Value::from_number(cur.to_number() - delta), local_scope);
        }
        return 0;
    }

    if (starts_with(low, "multiply ")) {
        std::string rest = raw.substr(9);
        size_t by_pos = find_top_level(rest, " by ");
        if (by_pos != std::string::npos) {
            std::string var_name = trim(rest.substr(0, by_pos));
            double factor = evaluate_expr(rest.substr(by_pos + 4), local_scope).to_number();
            Value cur = get_var(var_name, local_scope);
            set_var(var_name, Value::from_number(cur.to_number() * factor), local_scope);
        }
        return 0;
    }

    if (starts_with(low, "divide ")) {
        std::string rest = raw.substr(7);
        size_t by_pos = find_top_level(rest, " by ");
        if (by_pos != std::string::npos) {
            std::string var_name = trim(rest.substr(0, by_pos));
            double divisor = evaluate_expr(rest.substr(by_pos + 4), local_scope).to_number();
            Value cur = get_var(var_name, local_scope);
            set_var(var_name, Value::from_number(divisor == 0.0 ? 0.0 : cur.to_number() / divisor), local_scope);
        }
        return 0;
    }

    if (starts_with(low, "increment atomic counter ")) {
        std::string name = trim(raw.substr(25));
        oxygen_atomic_counter_t *c = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            c = atomics_[name];
        }
        if (c) oxygen_atomic_increment(c);
        return 0;
    }

    if (starts_with(low, "increment ")) {
        std::string var_name = trim(raw.substr(10));
        Value cur = get_var(var_name, local_scope);
        set_var(var_name, Value::from_number(cur.to_number() + 1.0), local_scope);
        return 0;
    }

    if (starts_with(low, "decrement ")) {
        std::string var_name = trim(raw.substr(10));
        Value cur = get_var(var_name, local_scope);
        set_var(var_name, Value::from_number(cur.to_number() - 1.0), local_scope);
        return 0;
    }

    if (starts_with(low, "sleep for ")) {
        std::string rest = raw.substr(10);
        size_t ms_pos = to_lower(rest).find(" millisecond");
        size_t sec_pos = to_lower(rest).find(" second");
        uint32_t ms = 0;
        if (ms_pos != std::string::npos) {
            ms = static_cast<uint32_t>(evaluate_expr(rest.substr(0, ms_pos), local_scope).to_number());
        } else if (sec_pos != std::string::npos) {
            ms = static_cast<uint32_t>(evaluate_expr(rest.substr(0, sec_pos), local_scope).to_number() * 1000.0);
        } else {
            ms = static_cast<uint32_t>(evaluate_expr(rest, local_scope).to_number());
        }
        oxygen_sleep_ms(ms);
        return 0;
    }

    if (starts_with(low, "create mutex ")) {
        std::string name = trim(raw.substr(13));
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (mutexes_.find(name) == mutexes_.end()) {
            mutexes_[name] = oxygen_mutex_create(name.c_str());
        }
        return 0;
    }

    if (starts_with(low, "lock mutex ")) {
        std::string name = trim(raw.substr(11));
        oxygen_mutex_handle_t *m = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            m = mutexes_[name];
        }
        if (m) oxygen_mutex_lock(m);
        return 0;
    }

    if (starts_with(low, "unlock mutex ")) {
        std::string name = trim(raw.substr(13));
        oxygen_mutex_handle_t *m = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            m = mutexes_[name];
        }
        if (m) oxygen_mutex_unlock(m);
        return 0;
    }

    if (starts_with(low, "create channel ")) {
        std::string name = trim(raw.substr(15));
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (channels_.find(name) == channels_.end()) {
            channels_[name] = oxygen_channel_create(name.c_str(), 128);
        }
        return 0;
    }

    if (starts_with(low, "send ") && find_top_level(raw, " to channel ") != std::string::npos) {
        size_t pos = find_top_level(raw, " to channel ");
        std::string msg_expr = trim(raw.substr(5, pos - 5));
        if (starts_with(to_lower(msg_expr), "text ")) msg_expr = trim(msg_expr.substr(5));
        std::string ch_name = trim(raw.substr(pos + 12));
        Value val = evaluate_expr(msg_expr, local_scope);
        oxygen_channel_handle_t *ch = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            ch = channels_[ch_name];
        }
        if (ch) oxygen_channel_send(ch, val.to_string().c_str());
        return 0;
    }

    if (starts_with(low, "receive message from channel ")) {
        std::string rest = raw.substr(29);
        size_t into_pos = find_top_level(rest, " into ");
        if (into_pos != std::string::npos) {
            std::string ch_name = trim(rest.substr(0, into_pos));
            std::string var_name = trim(rest.substr(into_pos + 6));
            oxygen_channel_handle_t *ch = nullptr;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                ch = channels_[ch_name];
            }
            if (ch) {
                char buf[1024];
                oxygen_channel_receive(ch, buf, sizeof(buf));
                set_var(var_name, Value::from_text(buf), local_scope);
            }
        }
        return 0;
    }

    if (starts_with(low, "create atomic counter ")) {
        std::string rest = raw.substr(22);
        size_t wv = find_top_level(rest, " with value ");
        std::string name = rest;
        int64_t init_val = 0;
        if (wv != std::string::npos) {
            name = trim(rest.substr(0, wv));
            init_val = static_cast<int64_t>(evaluate_expr(rest.substr(wv + 12), local_scope).to_number());
        }
        std::lock_guard<std::mutex> lock(state_mutex_);
        atomics_[name] = oxygen_atomic_create(name.c_str(), init_val);
        return 0;
    }

    if (starts_with(low, "read atomic counter ") && find_top_level(raw, " into ") != std::string::npos) {
        size_t into_pos = find_top_level(raw, " into ");
        std::string name = trim(raw.substr(20, into_pos - 20));
        std::string var_name = trim(raw.substr(into_pos + 6));
        oxygen_atomic_counter_t *c = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            c = atomics_[name];
        }
        if (c) {
            set_var(var_name, Value::from_number(static_cast<double>(oxygen_atomic_read(c))), local_scope);
        }
        return 0;
    }

    // Run task: run task <name> [with <arg1>, <arg2>] [in background [as <handle>]]
    if (starts_with(low, "run task ")) {
        std::string rest = raw.substr(9);
        bool background = false;
        std::string handle_name;
        size_t bg_pos = find_top_level(rest, " in background");
        if (bg_pos != std::string::npos) {
            background = true;
            std::string after_bg = trim(rest.substr(bg_pos + 14));
            if (starts_with(to_lower(after_bg), "as ")) {
                handle_name = trim(after_bg.substr(3));
            }
            rest = trim(rest.substr(0, bg_pos));
        }

        std::string task_name = rest;
        std::vector<Value> args;
        size_t with_pos = find_top_level(rest, " with ");
        if (with_pos != std::string::npos) {
            task_name = trim(rest.substr(0, with_pos));
            for (const auto &a : split_top_level_commas(rest.substr(with_pos + 6))) {
                args.push_back(evaluate_expr(a, local_scope));
            }
        }

        TaskDefinition def;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto it = tasks_.find(task_name);
            if (it != tasks_.end()) {
                def = it->second;
                found = true;
            }
        }
        if (!found) {
            std::cerr << "Oxygen error: undefined task '" << task_name << "'" << std::endl;
            return 1;
        }

        if (background) {
            auto t = std::make_shared<std::thread>([this, def, args]() {
                Scope task_scope;
                for (size_t idx = 0; idx < def.parameter_names.size(); ++idx) {
                    task_scope.vars[def.parameter_names[idx]] = idx < args.size() ? args[idx] : Value();
                }
                this->execute_block(def.body_lines, task_scope);
            });
            std::lock_guard<std::mutex> lock(state_mutex_);
            all_threads_.push_back(t);
            if (!handle_name.empty()) {
                thread_handles_[handle_name] = t;
            }
        } else {
            invoke_task(task_name, args);
        }
        return 0;
    }

    if (low == "wait for all background tasks to finish" || low == "wait for all tasks") {
        std::vector<std::shared_ptr<std::thread>> pending;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            pending = all_threads_;
            all_threads_.clear();
            thread_handles_.clear();
        }
        for (auto &t : pending) {
            if (t && t->joinable()) t->join();
        }
        return 0;
    }

    if (starts_with(low, "wait for task ")) {
        std::string handle_name = trim(raw.substr(14));
        std::shared_ptr<std::thread> t;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto it = thread_handles_.find(handle_name);
            if (it != thread_handles_.end()) {
                t = it->second;
                thread_handles_.erase(it);
            }
        }
        if (t && t->joinable()) t->join();
        return 0;
    }

    for (const auto &kv : catalog_) {
        if (starts_with(low, kv.first)) {
            return 0;
        }
    }

    return 0;
}

} // namespace oxygen
