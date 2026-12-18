#include "config_store.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <variant>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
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
                            if (pos_ + 4 > s_.size()) return false;
                            unsigned int cp = 0;
                            for (int i = 0; i < 4; ++i) {
                                char h = s_[pos_++];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= (unsigned int)(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= (unsigned int)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= (unsigned int)(h - 'A' + 10);
                                else return false;
                            }
                            if (cp < 0x80) {
                                out.push_back((char)cp);
                            } else if (cp < 0x800) {
                                out.push_back((char)(0xC0 | (cp >> 6)));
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
            return static_cast<float>(std::clamp(v, 0.0, 1.0));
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
        os << "  \"network_latency_ms\": " << cfg.network_latency_ms << ",\n";
        os << "  \"view_mode\": "; WriteJsonString(os, cfg.view_mode); os << ",\n";
        os << "  \"block_direct_audio\": " << (cfg.block_direct_audio ? "true" : "false") << ",\n";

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
            os << ", \"volume\": " << in.volume << ", \"muted\": " << (in.muted ? "true" : "false") << "}";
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

            os << "      \"inputs\": [";
            for (size_t j = 0; j < ch.inputs.size(); ++j) {
                const auto& ci = ch.inputs[j];
                os << "{\"kind\": "; WriteJsonString(os, ci.kind);
                os << ", \"name\": "; WriteJsonString(os, ci.name);
                os << ", \"volume\": " << ci.volume << ", \"muted\": " << (ci.muted ? "true" : "false") << "}";
                if (j + 1 < ch.inputs.size()) os << ", ";
            }
            os << "],\n";

            os << "      \"channel_sources\": [";
            for (size_t j = 0; j < ch.channel_sources.size(); ++j) {
                WriteJsonString(os, ch.channel_sources[j]);
                if (j + 1 < ch.channel_sources.size()) os << ", ";
            }
            os << "],\n";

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

                if (auto* ins = item.Get("inputs"); ins && ins->IsArray()) {
                    for (const auto& ci_val : *ins->AsArray()) {
                        if (!ci_val.IsObject()) continue;
                        SavedChannelInput ci;
                        if (auto* k = ci_val.Get("kind")) ci.kind = k->AsString();
                        if (auto* n = ci_val.Get("name")) ci.name = n->AsString();
                        if (auto* v = ci_val.Get("volume")) ci.volume = ClampVolume(v->AsNumber(1.0));
                        if (auto* mu = ci_val.Get("muted")) ci.muted = mu->AsBool(false);
                        if (!ci.name.empty() && !ci.kind.empty()) ch.inputs.push_back(std::move(ci));
                    }
                }
                if (auto* srcs = item.Get("channel_sources"); srcs && srcs->IsArray()) {
                    for (const auto& s : *srcs->AsArray()) {
                        if (s.IsString()) ch.channel_sources.push_back(s.AsString());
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

    bool SaveConfigToFile(const std::string& path, const AppConfig& cfg) {
        if (path.empty()) return false;
        std::error_code ec;
        std::filesystem::path target = PathFromUtf8(path);
        if (target.has_parent_path()) {
            std::filesystem::create_directories(target.parent_path(), ec);
            if (ec) return false;
        }
        std::filesystem::path tmp = target;
        tmp += ".tmp";

        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs) return false;
            std::string json = SerializeConfigJson(cfg);
            ofs.write(json.data(), (std::streamsize)json.size());
            ofs.flush();
            if (!ofs) return false;
        }

        std::filesystem::rename(tmp, target, ec);
        if (ec) {
            // On Windows, rename fails if target exists on some filesystems/APIs; remove + rename fallback
            std::filesystem::remove(target, ec);
            ec.clear();
            std::filesystem::rename(tmp, target, ec);
            if (ec) return false;
        }
        return true;
    }

    bool LoadConfigFromFile(const std::string& path, AppConfig* out) {
        if (path.empty() || !out) return false;
        std::ifstream ifs(PathFromUtf8(path), std::ios::binary);
        if (!ifs) return false;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        return ParseConfigJson(ss.str(), out);
    }

}
