#include "config_store.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string_view>
#include <variant>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace config {

    namespace {

        // Minimal recursive-descent JSON value & parser
        struct JsonValue;
        using JsonArray = std::vector<JsonValue>;
        using JsonObject = std::unordered_map<std::string, JsonValue>;

        struct JsonValue {
            using Variant = std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject>;
            Variant data{ nullptr };

            bool IsObject() const { return std::holds_alternative<JsonObject>(data); }
            bool IsArray() const { return std::holds_alternative<JsonArray>(data); }
            bool IsString() const { return std::holds_alternative<std::string>(data); }
            bool IsNumber() const { return std::holds_alternative<double>(data); }
            bool IsBool() const { return std::holds_alternative<bool>(data); }

            const JsonObject* AsObject() const { return std::get_if<JsonObject>(&data); }
            const JsonArray* AsArray() const { return std::get_if<JsonArray>(&data); }

            std::string AsString(const std::string& def = "") const {
                if (auto* s = std::get_if<std::string>(&data)) return *s;
                return def;
            }
            double AsNumber(double def = 0.0) const {
                if (auto* n = std::get_if<double>(&data)) return *n;
                return def;
            }
            bool AsBool(bool def = false) const {
                if (auto* b = std::get_if<bool>(&data)) return *b;
                return def;
            }
            const JsonValue* Get(const std::string& key) const {
                auto* obj = AsObject();
                if (!obj) return nullptr;
                auto it = obj->find(key);
                return it != obj->end() ? &it->second : nullptr;
            }
        };

        class JsonParser {
        public:
            explicit JsonParser(const std::string& src) : s_(src) {}

            bool Parse(JsonValue& out) {
                SkipWs();
                if (!ParseValue(out)) return false;
                SkipWs();
                return pos_ == s_.size();
            }

        private:
            void SkipWs() {
                while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
                    ++pos_;
                }
            }

            bool Consume(char ch) {
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ch) {
                    ++pos_;
                    return true;
                }
                return false;
            }

            bool ParseValue(JsonValue& out) {
                SkipWs();
                if (pos_ >= s_.size()) return false;
                char c = s_[pos_];
                if (c == '{') return ParseObject(out);
                if (c == '[') return ParseArray(out);
                if (c == '"') {
                    std::string str;
                    if (!ParseString(str)) return false;
                    out.data = std::move(str);
                    return true;
                }
                if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
                    pos_ += 4;
                    out.data = true;
                    return true;
                }
                if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
                    pos_ += 5;
                    out.data = false;
                    return true;
                }
                if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
                    pos_ += 4;
                    out.data = nullptr;
                    return true;
                }
                if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
                    return ParseNumber(out);
                }
                return false;
            }

            bool ParseHex4(uint32_t* out) {
                if (pos_ + 4 > s_.size()) return false;
                uint32_t v = 0;
                for (int i = 0; i < 4; ++i) {
                    char h = s_[pos_++];
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (uint32_t)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (uint32_t)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (uint32_t)(h - 'A' + 10);
                    else return false;
                }
                *out = v;
                return true;
            }

            bool ParseString(std::string& out) {
                if (pos_ >= s_.size() || s_[pos_] != '"') return false;
                ++pos_;
                out.clear();
                while (pos_ < s_.size()) {
                    char c = s_[pos_++];
                    if (c == '"') return true;
                    if (c == '\\') {
                        if (pos_ >= s_.size()) return false;
                        char esc = s_[pos_++];
                        switch (esc) {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u': {
                            uint32_t cp = 0;
                            if (!ParseHex4(&cp)) return false;
                            if (cp >= 0xD800 && cp <= 0xDFFF) {
                                // Half of a character above U+FFFF; without its other half it is U+FFFD.
                                const size_t after = pos_;
                                uint32_t low = 0;
                                if (cp <= 0xDBFF && s_.compare(pos_, 2, "\\u") == 0) {
                                    pos_ += 2;
                                    if (!ParseHex4(&low)) return false;
                                }
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                                } else {
                                    cp = 0xFFFD;
                                    pos_ = after;
                                }
                            }
                            if (cp < 0x80) {
                                out.push_back((char)cp);
                            } else if (cp < 0x800) {
                                out.push_back((char)(0xC0 | (cp >> 6)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            } else if (cp >= 0x10000) {
                                out.push_back((char)(0xF0 | (cp >> 18)));
                                out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back((char)(0xE0 | (cp >> 12)));
                                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            }
                            break;
                        }
                        default: return false;
                        }
                    } else {
                        out.push_back(c);
                    }
                }
                return false;
            }

            bool ParseNumber(JsonValue& out) {
                const char* start = s_.c_str() + pos_;
                char* end = nullptr;
                double val = std::strtod(start, &end);
                if (end == start || !std::isfinite(val)) return false;
                pos_ = (size_t)(end - s_.c_str());
                out.data = val;
                return true;
            }

            bool ParseArray(JsonValue& out) {
                if (!Consume('[')) return false;
                JsonArray arr;
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    ++pos_;
                    out.data = std::move(arr);
                    return true;
                }
                while (true) {
                    JsonValue elem;
                    if (!ParseValue(elem)) return false;
                    arr.push_back(std::move(elem));
                    if (Consume(']')) {
                        out.data = std::move(arr);
                        return true;
                    }
                    if (!Consume(',')) return false;
                }
            }

            bool ParseObject(JsonValue& out) {
                if (!Consume('{')) return false;
                JsonObject obj;
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    ++pos_;
                    out.data = std::move(obj);
                    return true;
                }
                while (true) {
                    SkipWs();
                    std::string key;
                    if (!ParseString(key)) return false;
                    if (!Consume(':')) return false;
                    JsonValue val;
                    if (!ParseValue(val)) return false;
                    obj[std::move(key)] = std::move(val);
                    if (Consume('}')) {
                        out.data = std::move(obj);
                        return true;
                    }
                    if (!Consume(',')) return false;
                }
            }

            const std::string& s_;
            size_t pos_ = 0;
        };

        void WriteJsonString(std::ostringstream& os, const std::string& s) {
            os << '"';
            for (unsigned char c : s) {
                switch (c) {
                case '"': os << "\\\""; break;
                case '\\': os << "\\\\"; break;
                case '\b': os << "\\b"; break;
                case '\f': os << "\\f"; break;
                case '\n': os << "\\n"; break;
                case '\r': os << "\\r"; break;
                case '\t': os << "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        os << buf;
                    } else {
                        os << (char)c;
                    }
                    break;
                }
            }
            os << '"';
        }

        std::filesystem::path PathFromUtf8(const std::string& utf8) {
            std::u8string u8(utf8.begin(), utf8.end());
            return std::filesystem::path(u8);
        }

        std::string PathToUtf8(const std::filesystem::path& p) {
            std::u8string u8 = p.u8string();
            return std::string(u8.begin(), u8.end());
        }

        float ClampVolume(double v) {
            if (!std::isfinite(v)) return 1.0f;
            return static_cast<float>(std::clamp(v, 0.0, (double)kMaxVolume));
        }

        uint32_t ReadU32(const JsonValue& obj, const char* key) {
            auto* v = obj.Get(key);
            double n = v ? v->AsNumber(0.0) : 0.0;
            return (n >= 0.0 && n <= 4294967295.0) ? static_cast<uint32_t>(n) : 0;
        }

        bool WriteWholeFile(const std::filesystem::path& path, const std::string& data) {
#ifdef _WIN32
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            DWORD written = 0;
            bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr) &&
                written == data.size() && FlushFileBuffers(h);
            return CloseHandle(h) && ok;
#else
            // The settings hold the LAN key. A file left behind would keep its wider permissions.
            unlink(path.c_str());
            int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd < 0) return false;
            size_t done = 0;
            while (done < data.size()) {
                ssize_t n = write(fd, data.data() + done, data.size() - done);
                if (n <= 0) break;
                done += (size_t)n;
            }
            bool ok = done == data.size() && fsync(fd) == 0;
            return close(fd) == 0 && ok;
#endif
        }

        // Readers, and a crash at any point, see either the old or the new file.
        bool SaveFileAtomically(const std::string& path, const std::string& data) {
            if (path.empty()) return false;
            std::error_code ec;
            std::filesystem::path target = PathFromUtf8(path);
            if (target.has_parent_path()) {
                std::filesystem::create_directories(target.parent_path(), ec);
                if (ec) return false;
            }
            std::filesystem::path tmp = target;
            tmp += ".tmp";
            bool ok = WriteWholeFile(tmp, data);
            if (ok) {
#ifdef _WIN32
                ok = MoveFileExW(tmp.c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
                std::filesystem::rename(tmp, target, ec);
                ok = !ec;
#endif
            }
            if (!ok) std::filesystem::remove(tmp, ec);
            return ok;
        }

        enum class ReadStatus { Ok, Missing, Failed };

        ReadStatus ReadWholeFile(const std::string& path, std::string* out) {
            std::error_code ec;
            if (path.empty()) return ReadStatus::Missing;
            std::filesystem::path p = PathFromUtf8(path);
            if (!std::filesystem::exists(p, ec)) return ec ? ReadStatus::Failed : ReadStatus::Missing;
            std::ifstream ifs(p, std::ios::binary);
            if (!ifs) return ReadStatus::Failed;
            out->assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
            return ifs.bad() ? ReadStatus::Failed : ReadStatus::Ok;
        }

        // Moves (or copies) the file to the first free of <path>.bak, <path>.bak1, ...
        std::string BackUpFile(const std::string& path, bool keep_original) {
            for (int i = 0; i < 1000; ++i) {
                std::string candidate = path + ".bak" + (i == 0 ? "" : std::to_string(i));
                std::error_code ec;
                if (std::filesystem::exists(PathFromUtf8(candidate), ec) || ec) continue;
                if (keep_original) {
                    std::filesystem::copy_file(PathFromUtf8(path), PathFromUtf8(candidate), ec);
                } else {
                    std::filesystem::rename(PathFromUtf8(path), PathFromUtf8(candidate), ec);
                }
                return ec ? "" : candidate;
            }
            return "";
        }

        uint32_t FileVersion(const JsonValue& root) {
            uint32_t v = ReadU32(root, "version");
            return v == 0 ? 1 : v;
        }

    }

    std::string DefaultConfigPath() {
#ifdef _WIN32
        PWSTR appdata = nullptr;
        std::filesystem::path dir;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)) && appdata) {
            dir = std::filesystem::path(appdata) / L"AudioRouter";
            CoTaskMemFree(appdata);
        } else {
            wchar_t* env = nullptr;
            size_t env_len = 0;
            if (_wdupenv_s(&env, &env_len, L"APPDATA") == 0 && env) {
                dir = std::filesystem::path(env) / L"AudioRouter";
                std::free(env);
            } else {
                dir = std::filesystem::current_path();
            }
        }
        return PathToUtf8(dir / L"config.json");
#elif defined(__APPLE__)
        const char* home = std::getenv("HOME");
        std::filesystem::path dir = home
            ? std::filesystem::path(home) / "Library" / "Application Support" / "AudioRouter"
            : std::filesystem::current_path();
        return (dir / "config.json").string();
#else
        const char* xdg = std::getenv("XDG_CONFIG_HOME");
        const char* home = std::getenv("HOME");
        std::filesystem::path dir;
        if (xdg && *xdg) dir = std::filesystem::path(xdg) / "AudioRouter";
        else if (home && *home) dir = std::filesystem::path(home) / ".config" / "AudioRouter";
        else dir = std::filesystem::current_path();
        return (dir / "config.json").string();
#endif
    }

    std::string SerializeConfigJson(const AppConfig& cfg) {
        std::ostringstream os;
        os << std::setprecision(6);
        os << "{\n";
        os << "  \"version\": " << kConfigVersion << ",\n";
        os << "  \"network_latency_ms\": " << cfg.network_latency_ms << ",\n";
        os << "  \"view_mode\": "; WriteJsonString(os, cfg.view_mode); os << ",\n";
        os << "  \"block_direct_audio\": " << (cfg.block_direct_audio ? "true" : "false") << ",\n";
        if (!cfg.lan_key.empty()) {
            os << "  \"lan_key\": "; WriteJsonString(os, cfg.lan_key); os << ",\n";
        }

        os << "  \"outputs\": [\n";
        for (size_t i = 0; i < cfg.outputs.size(); ++i) {
            const auto& o = cfg.outputs[i];
            os << "    {\"device_name\": "; WriteJsonString(os, o.device_name);
            os << ", \"volume\": " << o.volume << ", \"muted\": " << (o.muted ? "true" : "false") << "}";
            if (i + 1 < cfg.outputs.size()) os << ",";
            os << "\n";
        }
        os << "  ],\n";

        os << "  \"inputs\": [\n";
        for (size_t i = 0; i < cfg.inputs.size(); ++i) {
            const auto& in = cfg.inputs[i];
            os << "    {\"kind\": "; WriteJsonString(os, in.kind);
            os << ", \"name\": "; WriteJsonString(os, in.name);
            os << ", \"volume\": " << in.volume << ", \"muted\": " << (in.muted ? "true" : "false");
            if (in.network_id != 0) os << ", \"network_id\": " << in.network_id;
            os << "}";
            if (i + 1 < cfg.inputs.size()) os << ",";
            os << "\n";
        }
        os << "  ],\n";

        os << "  \"channels\": [\n";
        for (size_t i = 0; i < cfg.channels.size(); ++i) {
            const auto& ch = cfg.channels[i];
            os << "    {\n";
            os << "      \"name\": "; WriteJsonString(os, ch.name); os << ",\n";
            os << "      \"volume\": " << ch.volume << ",\n";
            os << "      \"muted\": " << (ch.muted ? "true" : "false") << ",\n";
            if (ch.sender_id != 0) os << "      \"sender_id\": " << ch.sender_id << ",\n";
            if (ch.last_signed_us != 0) os << "      \"last_signed_us\": " << ch.last_signed_us << ",\n";

            os << "      \"inputs\": [";
            for (size_t j = 0; j < ch.inputs.size(); ++j) {
                const auto& ci = ch.inputs[j];
                os << "{\"kind\": "; WriteJsonString(os, ci.kind);
                os << ", \"name\": "; WriteJsonString(os, ci.name);
                os << ", \"volume\": " << ci.volume << ", \"muted\": " << (ci.muted ? "true" : "false");
                if (ci.network_id != 0) os << ", \"network_id\": " << ci.network_id;
                os << "}";
                if (j + 1 < ch.inputs.size()) os << ", ";
            }
            os << "],\n";

            os << "      \"channel_sources\": [";
            for (size_t j = 0; j < ch.channel_sources.size(); ++j) {
                WriteJsonString(os, ch.channel_sources[j]);
                if (j + 1 < ch.channel_sources.size()) os << ", ";
            }
            os << "],\n";

            if (!ch.channel_source_indexes.empty()) {
                os << "      \"channel_source_indexes\": [";
                for (size_t j = 0; j < ch.channel_source_indexes.size(); ++j) {
                    os << ch.channel_source_indexes[j];
                    if (j + 1 < ch.channel_source_indexes.size()) os << ", ";
                }
                os << "],\n";
            }

            os << "      \"outputs\": [";
            for (size_t j = 0; j < ch.outputs.size(); ++j) {
                WriteJsonString(os, ch.outputs[j]);
                if (j + 1 < ch.outputs.size()) os << ", ";
            }
            os << "],\n";

            os << "      \"streams\": [";
            for (size_t j = 0; j < ch.streams.size(); ++j) {
                const auto& st = ch.streams[j];
                os << "{\"target_name\": "; WriteJsonString(os, st.target_name);
                os << ", \"ip\": "; WriteJsonString(os, st.ip);
                os << ", \"port\": " << st.port << "}";
                if (j + 1 < ch.streams.size()) os << ", ";
            }
            os << "]\n";
            os << "    }";
            if (i + 1 < cfg.channels.size()) os << ",";
            os << "\n";
        }
        os << "  ],\n";

        os << "  \"graph_positions\": {\n";
        size_t gp_idx = 0;
        for (const auto& [key, pos] : cfg.graph_positions) {
            os << "    "; WriteJsonString(os, key);
            os << ": {\"x\": " << pos.x << ", \"y\": " << pos.y << "}";
            if (++gp_idx < cfg.graph_positions.size()) os << ",";
            os << "\n";
        }
        os << "  }\n";
        os << "}\n";
        return os.str();
    }

    bool ParseConfigJson(const std::string& json, AppConfig* out) {
        if (!out) return false;
        JsonValue root;
        JsonParser parser(json);
        if (!parser.Parse(root) || !root.IsObject()) return false;

        AppConfig parsed;
        if (auto* v = root.Get("network_latency_ms"); v && v->IsNumber()) {
            parsed.network_latency_ms = (uint32_t)std::max(10.0, std::min(100.0, v->AsNumber(30.0)));
        }
        if (auto* v = root.Get("view_mode"); v && v->IsString()) {
            std::string m = v->AsString("cards");
            parsed.view_mode = (m == "graph") ? "graph" : "cards";
        }
        if (auto* v = root.Get("block_direct_audio"); v && v->IsBool()) {
            parsed.block_direct_audio = v->AsBool(false);
        }
        if (auto* v = root.Get("lan_key"); v && v->IsString()) parsed.lan_key = v->AsString();

        if (auto* arr = root.Get("outputs"); arr && arr->IsArray()) {
            for (const auto& item : *arr->AsArray()) {
                if (!item.IsObject()) continue;
                SavedOutput o;
                if (auto* n = item.Get("device_name")) o.device_name = n->AsString();
                if (auto* vol = item.Get("volume")) o.volume = ClampVolume(vol->AsNumber(1.0));
                if (auto* m = item.Get("muted")) o.muted = m->AsBool(false);
                if (!o.device_name.empty()) parsed.outputs.push_back(std::move(o));
            }
        }

        if (auto* arr = root.Get("inputs"); arr && arr->IsArray()) {
            for (const auto& item : *arr->AsArray()) {
                if (!item.IsObject()) continue;
                SavedInput in;
                if (auto* k = item.Get("kind")) in.kind = k->AsString();
                if (auto* n = item.Get("name")) in.name = n->AsString();
                if (auto* vol = item.Get("volume")) in.volume = ClampVolume(vol->AsNumber(1.0));
                if (auto* m = item.Get("muted")) in.muted = m->AsBool(false);
                in.network_id = ReadU32(item, "network_id");
                if (!in.name.empty() && !in.kind.empty()) parsed.inputs.push_back(std::move(in));
            }
        }

        if (auto* arr = root.Get("channels"); arr && arr->IsArray()) {
            for (const auto& item : *arr->AsArray()) {
                if (!item.IsObject()) continue;
                SavedChannel ch;
                if (auto* n = item.Get("name")) ch.name = n->AsString();
                if (ch.name.empty()) continue;
                if (auto* vol = item.Get("volume")) ch.volume = ClampVolume(vol->AsNumber(1.0));
                if (auto* m = item.Get("muted")) ch.muted = m->AsBool(false);
                ch.sender_id = ReadU32(item, "sender_id");
                if (auto* t = item.Get("last_signed_us")) {
                    const double us = t->AsNumber(0.0);
                    if (us > 0.0 && us < 9007199254740992.0) ch.last_signed_us = static_cast<uint64_t>(us);
                }

                if (auto* ins = item.Get("inputs"); ins && ins->IsArray()) {
                    for (const auto& ci_val : *ins->AsArray()) {
                        if (!ci_val.IsObject()) continue;
                        SavedChannelInput ci;
                        if (auto* k = ci_val.Get("kind")) ci.kind = k->AsString();
                        if (auto* n = ci_val.Get("name")) ci.name = n->AsString();
                        if (auto* v = ci_val.Get("volume")) ci.volume = ClampVolume(v->AsNumber(1.0));
                        if (auto* mu = ci_val.Get("muted")) ci.muted = mu->AsBool(false);
                        ci.network_id = ReadU32(ci_val, "network_id");
                        if (!ci.name.empty() && !ci.kind.empty()) ch.inputs.push_back(std::move(ci));
                    }
                }
                if (auto* srcs = item.Get("channel_sources"); srcs && srcs->IsArray()) {
                    for (const auto& s : *srcs->AsArray()) {
                        if (s.IsString()) ch.channel_sources.push_back(s.AsString());
                    }
                }
                if (auto* idx = item.Get("channel_source_indexes"); idx && idx->IsArray()) {
                    for (const auto& i : *idx->AsArray()) {
                        const double n = i.AsNumber(-1.0);
                        ch.channel_source_indexes.push_back(n >= 0.0 && n < (double)UINT32_MAX
                            ? static_cast<uint32_t>(n) : UINT32_MAX);
                    }
                }
                if (auto* outs = item.Get("outputs"); outs && outs->IsArray()) {
                    for (const auto& o : *outs->AsArray()) {
                        if (o.IsString()) ch.outputs.push_back(o.AsString());
                    }
                }
                if (auto* sts = item.Get("streams"); sts && sts->IsArray()) {
                    for (const auto& st_val : *sts->AsArray()) {
                        if (!st_val.IsObject()) continue;
                        SavedStream st;
                        if (auto* tn = st_val.Get("target_name")) st.target_name = tn->AsString();
                        if (auto* ip = st_val.Get("ip")) st.ip = ip->AsString();
                        if (auto* p = st_val.Get("port")) {
                            double port_num = p->AsNumber(47991.0);
                            if (std::isfinite(port_num) && port_num >= 1.0 && port_num <= 65535.0) {
                                st.port = static_cast<uint16_t>(port_num);
                            }
                        }
                        if (!st.ip.empty()) ch.streams.push_back(std::move(st));
                    }
                }
                parsed.channels.push_back(std::move(ch));
            }
        }

        if (auto* gp = root.Get("graph_positions"); gp && gp->IsObject()) {
            for (const auto& [key, val] : *gp->AsObject()) {
                if (!val.IsObject()) continue;
                SavedGraphPos pos;
                if (auto* x = val.Get("x")) {
                    double xv = x->AsNumber(0.0);
                    if (std::isfinite(xv)) pos.x = (float)xv;
                }
                if (auto* y = val.Get("y")) {
                    double yv = y->AsNumber(0.0);
                    if (std::isfinite(yv)) pos.y = (float)yv;
                }
                parsed.graph_positions[key] = pos;
            }
        }

        *out = std::move(parsed);
        return true;
    }

    std::vector<std::vector<size_t>> ResolveChannelSources(const std::vector<SavedChannel>& channels) {
        std::vector<std::vector<size_t>> result(channels.size());
        for (size_t target = 0; target < channels.size(); ++target) {
            const auto& names = channels[target].channel_sources;
            const auto& indexes = channels[target].channel_source_indexes;
            for (size_t i = 0; i < names.size(); ++i) {
                // An index that does not fit its name is from a file that was edited by hand.
                if (indexes.size() == names.size() && indexes[i] < channels.size() &&
                    channels[indexes[i]].name == names[i]) {
                    result[target].push_back(indexes[i]);
                    continue;
                }
                for (size_t c = channels.size(); c-- > 0;) {
                    if (c == target || channels[c].name != names[i]) continue;
                    result[target].push_back(c);
                    break;
                }
            }
        }
        return result;
    }

    namespace {
        constexpr std::string_view kChannelPositionPrefix = "channel:";

        // The number in "channel:3", or 0 if the key has another form.
        uint32_t ChannelPositionNumber(const std::string& key) {
            if (!key.starts_with(kChannelPositionPrefix)) return 0;
            const char* begin = key.data() + kChannelPositionPrefix.size();
            const char* end = key.data() + key.size();
            uint32_t number = 0;
            const auto [parsed_to, error] = std::from_chars(begin, end, number);
            return error == std::errc() && parsed_to == end ? number : 0;
        }
    }

    std::string PositionKeyForFile(const std::string& key, const std::vector<uint32_t>& channel_ids) {
        const uint32_t id = ChannelPositionNumber(key);
        if (id == 0) return key;
        const auto it = std::find(channel_ids.begin(), channel_ids.end(), id);
        if (it == channel_ids.end()) return "";
        return std::string(kChannelPositionPrefix) + std::to_string(it - channel_ids.begin() + 1);
    }

    std::string PositionKeyFromFile(const std::string& key, const std::vector<uint32_t>& channel_ids) {
        const uint32_t place = ChannelPositionNumber(key);
        if (place == 0) return key;
        if (place > channel_ids.size() || channel_ids[place - 1] == 0) return "";
        return std::string(kChannelPositionPrefix) + std::to_string(channel_ids[place - 1]);
    }

    bool SaveConfigToFile(const std::string& path, const AppConfig& cfg) {
        return SaveFileAtomically(path, SerializeConfigJson(cfg));
    }

    bool LoadConfigFromFile(const std::string& path, AppConfig* out) {
        std::string json;
        return out && ReadWholeFile(path, &json) == ReadStatus::Ok && ParseConfigJson(json, out);
    }

    LoadResult LoadConfigWithBackup(const std::string& path, AppConfig* out) {
#ifndef _WIN32
        // Older versions let other users read the file, and with it the LAN key. Backups copy its mode.
        struct stat st {};
        if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 077) != 0) {
            (void)chmod(path.c_str(), st.st_mode & 0700);
        }
#endif
        std::string json;
        switch (ReadWholeFile(path, &json)) {
        case ReadStatus::Missing: return { LoadStatus::Missing, "", true };
        case ReadStatus::Failed: return { LoadStatus::Unreadable, "", false };
        default: break;
        }

        if (!ParseConfigJson(json, out)) {
            std::string backup = BackUpFile(path, false);
            return { LoadStatus::Corrupt, backup, !backup.empty() };
        }
        JsonValue root;
        if (JsonParser(json).Parse(root) && FileVersion(root) > kConfigVersion) {
            std::string backup = BackUpFile(path, true);
            return { LoadStatus::NewerVersion, backup, !backup.empty() };
        }
        return { LoadStatus::Loaded, "", true };
    }

    // -------------------------------------------------------------------------
    // Router-Only Mode state
    // -------------------------------------------------------------------------

    std::string DefaultRouterStatePath() {
        std::filesystem::path p = PathFromUtf8(DefaultConfigPath());
        return PathToUtf8(p.replace_filename("router_state.json"));
    }

    std::string SerializeRouterStateJson(const RouterState& state) {
        std::ostringstream os;
        os << "{\n  \"version\": 1,\n  \"owner_pid\": " << state.owner_pid << ",\n";
        os << "  \"previous_default_device\": "; WriteJsonString(os, state.previous_default_device);
        if (!state.previous_communications_device.empty()) {
            os << ",\n  \"previous_communications_device\": ";
            WriteJsonString(os, state.previous_communications_device);
        }
        os << ",\n  \"muted_sessions\": [";
        for (size_t i = 0; i < state.muted_sessions.size(); ++i) {
            const auto& m = state.muted_sessions[i];
            os << (i == 0 ? "\n" : ",\n") << "    {\"endpoint\": "; WriteJsonString(os, m.endpoint);
            os << ", \"instance\": "; WriteJsonString(os, m.instance);
            os << ", \"session\": "; WriteJsonString(os, m.session);
            os << "}";
        }
        os << "\n  ]\n}\n";
        return os.str();
    }

    bool ParseRouterStateJson(const std::string& json, RouterState* out) {
        JsonValue root;
        JsonParser parser(json);
        if (!out || !parser.Parse(root) || !root.IsObject()) return false;
        RouterState parsed;
        parsed.owner_pid = ReadU32(root, "owner_pid");
        if (auto* v = root.Get("previous_default_device")) parsed.previous_default_device = v->AsString();
        if (auto* v = root.Get("previous_communications_device")) {
            parsed.previous_communications_device = v->AsString();
        }
        if (auto* arr = root.Get("muted_sessions"); arr && arr->IsArray()) {
            for (const auto& item : *arr->AsArray()) {
                MutedSession m;
                if (auto* v = item.Get("endpoint")) m.endpoint = v->AsString();
                if (auto* v = item.Get("instance")) m.instance = v->AsString();
                if (auto* v = item.Get("session")) m.session = v->AsString();
                if (!m.endpoint.empty() && !m.instance.empty()) parsed.muted_sessions.push_back(std::move(m));
            }
        }
        *out = std::move(parsed);
        return true;
    }

    std::vector<size_t> TakeSessionsToUnmute(std::vector<MutedSession>& saved,
        const std::vector<MutedSession>& live) {
        std::vector<bool> unmute(live.size(), false);
        std::vector<MutedSession> remaining;
        for (auto& s : saved) {
            bool found = false;
            for (size_t i = 0; i < live.size(); ++i) {
                if (live[i].endpoint == s.endpoint && live[i].instance == s.instance) {
                    unmute[i] = found = true;
                }
            }
            if (!found && !s.session.empty()) {
                for (size_t i = 0; i < live.size(); ++i) {
                    if (live[i].endpoint == s.endpoint && live[i].session == s.session) {
                        unmute[i] = found = true;
                    }
                }
            }
            // Without an app identity a later run could never be recognised.
            if (!found && !s.session.empty()) remaining.push_back(std::move(s));
        }
        saved = std::move(remaining);

        std::vector<size_t> result;
        for (size_t i = 0; i < live.size(); ++i) {
            if (unmute[i]) result.push_back(i);
        }
        return result;
    }

    void RouterStateJournal::Open(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        path_ = path;
        state_ = {};
        std::string json;
        switch (ReadWholeFile(path, &json)) {
        case ReadStatus::Ok:
            if (!ParseRouterStateJson(json, &state_) && BackUpFile(path, false).empty()) read_only_ = true;
            break;
        case ReadStatus::Failed: read_only_ = true; break;
        default: break;
        }
    }

    bool RouterStateJournal::Update(const std::function<void(RouterState&)>& change) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (read_only_) return false;
        RouterState next = state_;
        change(next);
        next.owner_pid = owner_pid_;
        if (!path_.empty()) {
            if (next.Empty()) {
                std::error_code ec;
                std::filesystem::remove(PathFromUtf8(path_), ec);
                if (ec) return false;
            } else if (!SaveFileAtomically(path_, SerializeRouterStateJson(next))) {
                return false;
            }
        }
        state_ = std::move(next);
        return true;
    }

    // -------------------------------------------------------------------------
    // Instance lock
    // -------------------------------------------------------------------------

    std::string DefaultInstanceLockPath() {
        std::filesystem::path p = PathFromUtf8(DefaultConfigPath());
        return PathToUtf8(p.replace_filename("instance.lock"));
    }

    InstanceLock::Result InstanceLock::Acquire(const std::string& path) {
        if (handle_ != -1) return Result::Acquired;
        const std::filesystem::path p = PathFromUtf8(path);
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
#ifdef _WIN32
        // Shared access, so that a virus scanner or backup reading the file is not taken for a copy.
        HANDLE file = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return Result::Unavailable;
        OVERLAPPED range{};
        if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range)) {
            const DWORD error = GetLastError();
            CloseHandle(file);
            return error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING
                ? Result::HeldByOther : Result::Unavailable;
        }
        handle_ = reinterpret_cast<intptr_t>(file);
#else
        int fd = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) return Result::Unavailable;
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const bool held = errno == EWOULDBLOCK;
            close(fd);
            return held ? Result::HeldByOther : Result::Unavailable;
        }
        handle_ = fd;
#endif
        return Result::Acquired;
    }

    void InstanceLock::Release() {
        if (handle_ == -1) return;
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
        close(static_cast<int>(handle_));
#endif
        handle_ = -1;
    }

}
