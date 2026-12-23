#include "memory_internal.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace wh {

using namespace memory_detail;

MemoryScope parse_memory_scope(const std::string& s) {
    std::string lower;
    lower.reserve(s.size());
    for (unsigned char c : s) lower.push_back(static_cast<char>(std::tolower(c)));
    if (lower == "global" || lower == "user") return MemoryScope::Global;
    return MemoryScope::Project;
}

MemoryLayer parse_memory_layer(const std::string& s) {
    std::string lower;
    lower.reserve(s.size());
    for (unsigned char c : s) lower.push_back(static_cast<char>(std::tolower(c)));
    if (lower == "episodic")   return MemoryLayer::Episodic;
    if (lower == "procedural") return MemoryLayer::Procedural;
    return MemoryLayer::Semantic;
}

double cosine_similarity(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.empty() || a.size() != b.size()) return 0.0;
    double dot = 0.0;
    double na  = 0.0;
    double nb  = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        const double va = static_cast<double>(a[i]);
        const double vb = static_cast<double>(b[i]);
        dot += va * vb;
        na  += va * va;
        nb  += vb * vb;
    }
    if (na <= 0.0 || nb <= 0.0) return 0.0;
    return dot / (std::sqrt(na) * std::sqrt(nb));
}

double cosine_similarity(const std::vector<double>& a, const std::vector<double>& b) {
    if (a.empty() || a.size() != b.size()) return 0.0;
    double dot = 0.0;
    double na  = 0.0;
    double nb  = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        dot += a[i] * b[i];
        na  += a[i] * a[i];
        nb  += b[i] * b[i];
    }
    if (na <= 0.0 || nb <= 0.0) return 0.0;
    return dot / (std::sqrt(na) * std::sqrt(nb));
}

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string format_iso8601_utc(int64_t ms) {
    if (ms <= 0) return "unknown";
    std::time_t secs = static_cast<std::time_t>(ms / 1000);
    std::tm tm_utc{};
#if defined(_WIN32)
    gmtime_s(&tm_utc, &secs);
#else
    gmtime_r(&secs, &tm_utc);
#endif
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return std::string(buf);
}

} // namespace

namespace memory_detail {

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string sanitize_single_line(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_ws = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_ws && !out.empty()) out.push_back(' ');
            prev_ws = true;
        } else {
            out.push_back(static_cast<char>(c));
            prev_ws = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string truncate_utf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return s.substr(0, cut);
}

Json entry_to_json(const MemoryEntry& e) {
    Json j = Json::object();
    j["id"]               = e.id;
    j["scope"]            = std::string(memory_scope_name(e.scope));
    j["layer"]            = std::string(memory_layer_name(e.layer));
    j["category"]         = e.category;
    j["title"]            = e.title;
    j["content"]          = e.content;
    Json tags = Json::array();
    for (const auto& t : e.tags) tags.push(t);
    j["tags"]             = std::move(tags);
    Json ents = Json::array();
    for (const auto& ent : e.entities) ents.push(ent);
    j["entities"]         = std::move(ents);
    j["pinned"]           = e.pinned;
    j["confidence"]       = e.confidence;
    j["created_at_ms"]    = e.created_at_ms;
    j["valid_from_ms"]    = e.valid_from_ms;
    j["valid_until_ms"]   = e.valid_until_ms;
    j["superseded_by"]    = e.superseded_by;
    j["source_model"]     = e.source_model;
    j["source_commit"]    = e.source_commit;
    j["access_count"]     = e.access_count;
    j["last_accessed_ms"] = e.last_accessed_ms;
    return j;
}

} // namespace memory_detail

namespace {

bool fold_latin1_utf8(unsigned char b0, unsigned char b1, char& out) {
    if (b0 != 0xC3u) return false;
    switch (b1) {
        case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85:
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5:
            out = 'a'; return true;
        case 0x87: case 0xA7:
            out = 'c'; return true;
        case 0x88: case 0x89: case 0x8A: case 0x8B:
        case 0xA8: case 0xA9: case 0xAA: case 0xAB:
            out = 'e'; return true;
        case 0x8C: case 0x8D: case 0x8E: case 0x8F:
        case 0xAC: case 0xAD: case 0xAE: case 0xAF:
            out = 'i'; return true;
        case 0x91: case 0xB1:
            out = 'n'; return true;
        case 0x92: case 0x93: case 0x94: case 0x95: case 0x96:
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6:
            out = 'o'; return true;
        case 0x99: case 0x9A: case 0x9B: case 0x9C:
        case 0xB9: case 0xBA: case 0xBB: case 0xBC:
            out = 'u'; return true;
        case 0x9D: case 0xBD: case 0xBF:
            out = 'y'; return true;
        default:
            return false;
    }
}

const std::unordered_set<std::string>& stopwords() {
    static const std::unordered_set<std::string> kStop = {
        "a", "an", "the", "and", "or", "but", "in", "on", "at", "to", "for",
        "of", "with", "by", "from", "as", "is", "are", "was", "were", "be",
        "been", "being", "it", "its", "this", "that", "these", "those", "we",
        "you", "they", "he", "she", "my", "our", "your", "has", "have", "had",
        "do", "does", "did", "not", "no", "so", "if", "then", "into", "about",
        "than", "can", "will", "just", "should", "would", "could", "also",
        "only", "very", "more", "most", "some", "any", "all", "such", "when",
        "where", "which", "who", "what", "how", "there", "here", "their",
        "o", "os", "um", "uma", "uns", "umas", "de", "do", "da", "dos", "das",
        "em", "no", "na", "nos", "nas", "por", "pelo", "pela", "para", "pra",
        "com", "sem", "sob", "sobre", "entre", "e", "ou", "mas", "que", "se",
        "ao", "aos", "como", "mais", "menos", "muito", "muita", "muitos",
        "muitas", "foi", "era", "sao", "ser", "esta", "estao", "ter", "tem",
        "seu", "sua", "seus", "suas", "isso", "isto", "aquilo", "esse", "essa",
        "este", "ele", "ela", "eles", "elas", "nao", "sim", "ja", "tambem",
        "ate", "onde", "quando", "qual", "quais", "porque", "pois"
    };
    return kStop;
}

std::vector<std::string> tokenize(const std::string& text, bool filter_stopwords = true) {
    std::vector<std::string> raw;
    std::string cur;
    std::string camel_cur;
    bool had_camel_split = false;
    std::vector<std::string> camel_parts;

    auto flush_word = [&]() {
        if (!camel_cur.empty()) {
            camel_parts.push_back(camel_cur);
            camel_cur.clear();
        }
        if (!cur.empty()) {
            if (cur.size() >= 2) {
                raw.push_back(cur);
            }
            if (had_camel_split && camel_parts.size() > 1) {
                for (const auto& part : camel_parts) {
                    if (part.size() >= 2 && part != cur) {
                        raw.push_back(part);
                    }
                }
            }
            cur.clear();
        }
        camel_parts.clear();
        had_camel_split = false;
    };

    bool prev_is_lower = false;
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80u) {
            if (std::isalnum(c)) {
                bool is_upper = (c >= 'A' && c <= 'Z');
                bool is_lower = (c >= 'a' && c <= 'z');
                char lc = is_upper ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
                if (is_upper && prev_is_lower && !camel_cur.empty()) {
                    camel_parts.push_back(camel_cur);
                    camel_cur.clear();
                    had_camel_split = true;
                }
                cur.push_back(lc);
                camel_cur.push_back(lc);
                prev_is_lower = is_lower;
            } else {
                flush_word();
                prev_is_lower = false;
            }
            ++i;
        } else {
            char folded = 0;
            if (i + 1 < n && fold_latin1_utf8(c, static_cast<unsigned char>(text[i + 1]), folded)) {
                cur.push_back(folded);
                camel_cur.push_back(folded);
                prev_is_lower = true;
                i += 2;
            } else {
                size_t seq_len = 1;
                if ((c & 0xE0u) == 0xC0u) seq_len = 2;
                else if ((c & 0xF0u) == 0xE0u) seq_len = 3;
                else if ((c & 0xF8u) == 0xF0u) seq_len = 4;
                if (i + seq_len > n) seq_len = n - i;
                if (seq_len == 3 && c == 0xE2u && i + 2 < n &&
                    static_cast<unsigned char>(text[i + 1]) == 0x80u) {
                    flush_word();
                    prev_is_lower = false;
                } else {
                    for (size_t k = 0; k < seq_len; ++k) {
                        cur.push_back(text[i + k]);
                        camel_cur.push_back(text[i + k]);
                    }
                    prev_is_lower = true;
                }
                i += seq_len;
            }
        }
    }
    flush_word();

    if (!filter_stopwords) return raw;

    const auto& stop = stopwords();
    std::vector<std::string> filtered;
    filtered.reserve(raw.size());
    for (const auto& tok : raw) {
        if (stop.find(tok) == stop.end()) {
            filtered.push_back(tok);
        }
    }
    if (filtered.empty() && !raw.empty()) {
        return raw;
    }
    return filtered;
}

std::string normalize_entity(const std::string& raw) {
    std::string s = trim(raw);
    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (s.size() > 2 && s[0] == '.' && s[1] == '/') {
        s.erase(0, 2);
    }
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::string entity_basename(const std::string& norm_entity) {
    size_t slash = norm_entity.rfind('/');
    if (slash == std::string::npos || slash + 1 >= norm_entity.size()) return {};
    return norm_entity.substr(slash + 1);
}

std::vector<std::string> expand_entity_keys(const std::string& raw) {
    std::vector<std::string> out;
    std::string norm = normalize_entity(raw);
    if (norm.empty()) return out;
    out.push_back(norm);
    std::string base = entity_basename(norm);
    if (!base.empty() && base != norm && base.size() >= 3) {
        out.push_back(base);
    }
    return out;
}

double jaccard_similarity(const std::unordered_set<std::string>& a,
                          const std::unordered_set<std::string>& b) {
    if (a.empty() && b.empty()) return 1.0;
    if (a.empty() || b.empty()) return 0.0;
    size_t inter = 0;
    const auto& smaller = (a.size() <= b.size()) ? a : b;
    const auto& larger  = (a.size() <= b.size()) ? b : a;
    for (const auto& tok : smaller) {
        if (larger.find(tok) != larger.end()) ++inter;
    }
    size_t uni = a.size() + b.size() - inter;
    return uni == 0 ? 0.0 : static_cast<double>(inter) / static_cast<double>(uni);
}

std::vector<std::string> dedup_strings(const std::vector<std::string>& in) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& item : in) {
        std::string t = trim(item);
        if (t.empty()) continue;
        std::string key = to_lower_ascii(t);
        if (seen.insert(key).second) {
            out.push_back(std::move(t));
        }
    }
    return out;
}

void merge_unique_strings(std::vector<std::string>& dst, const std::vector<std::string>& src) {
    std::unordered_set<std::string> seen;
    for (const auto& s : dst) seen.insert(to_lower_ascii(trim(s)));
    for (const auto& s : src) {
        std::string t = trim(s);
        if (t.empty()) continue;
        if (seen.insert(to_lower_ascii(t)).second) {
            dst.push_back(std::move(t));
        }
    }
}

bool entry_from_json(const Json& j, MemoryEntry& out) {
    if (!j.is_object()) return false;
    out = MemoryEntry{};
    out.id               = j.get("id").as_str();
    if (out.id.empty()) return false;
    out.scope            = parse_memory_scope(j.get("scope").as_str("project"));
    out.layer            = parse_memory_layer(j.get("layer").as_str("semantic"));
    out.category         = j.get("category").as_str("general");
    out.title            = j.get("title").as_str();
    out.content          = j.get("content").as_str();
    for (const auto& t : j.get("tags").as_arr()) {
        if (t.is_string() && !t.as_str().empty()) out.tags.push_back(t.as_str());
    }
    for (const auto& ent : j.get("entities").as_arr()) {
        if (ent.is_string() && !ent.as_str().empty()) out.entities.push_back(ent.as_str());
    }
    out.pinned           = j.get("pinned").as_bool(false);
    out.confidence       = std::clamp(j.get("confidence").as_num(0.9), 0.0, 1.0);
    out.created_at_ms    = j.get("created_at_ms").as_int(0);
    out.valid_from_ms    = j.get("valid_from_ms").as_int(out.created_at_ms);
    out.valid_until_ms   = j.get("valid_until_ms").as_int(0);
    out.superseded_by    = j.get("superseded_by").as_str();
    out.source_model     = j.get("source_model").as_str();
    out.source_commit    = j.get("source_commit").as_str();
    out.access_count     = static_cast<uint32_t>(std::max<int64_t>(0, j.get("access_count").as_int(0)));
    out.last_accessed_ms = j.get("last_accessed_ms").as_int(0);
    return true;
}

bool append_jsonl_line(const std::filesystem::path& file_path, const std::string& json_line) {
    std::error_code ec;
    if (file_path.has_parent_path()) {
        std::filesystem::create_directories(file_path.parent_path(), ec);
    }
    FILE* fp = std::fopen(file_path.string().c_str(), "ab");
    if (!fp) return false;
    std::string payload = json_line;
    payload.push_back('\n');
    bool ok = (std::fwrite(payload.data(), 1, payload.size(), fp) == payload.size());
    if (ok) ok = ledger_detail::flush_and_sync(fp);
    if (std::fclose(fp) != 0) ok = false;
    return ok;
}

std::string resolve_embeddings_url(const std::string& endpoint) {
    std::string url = trim(endpoint);
    if (url.empty()) return {};
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.find("/embeddings") != std::string::npos) return url;
    if (url.size() >= 3 && url.compare(url.size() - 3, 3, "/v1") == 0) {
        return url + "/embeddings";
    }
    return url + "/v1/embeddings";
}

std::vector<float> fetch_embedding_http(const EmbeddingConfig& cfg, const std::string& text) {
    if (!cfg.enabled || cfg.endpoint.empty() || text.empty()) return {};
    std::string url = resolve_embeddings_url(cfg.endpoint);
    if (url.empty()) return {};

    Json req = Json::object();
    req["model"] = cfg.model.empty() ? std::string("text-embedding-3-small") : cfg.model;
    req["input"] = text;

    HttpResponse resp = http_post_json(url, req.dump(), cfg.timeout_ms, cfg.api_key);
    if (resp.status_code < 200 || resp.status_code >= 300 || resp.body.empty()) {
        return {};
    }
    Json parsed;
    if (!Json::try_parse(resp.body, parsed) || !parsed.is_object()) return {};
    const Json& data = parsed.get("data");
    if (!data.is_array() || data.as_arr().empty()) return {};
    const Json& first = data.as_arr()[0];
    if (!first.is_object()) return {};
    const Json& emb = first.get("embedding");
    if (!emb.is_array() || emb.as_arr().empty()) return {};

    std::vector<float> vec;
    vec.reserve(emb.as_arr().size());
    for (const auto& v : emb.as_arr()) {
        if (!v.is_number()) return {};
        vec.push_back(static_cast<float>(v.as_num(0.0)));
    }
    return vec;
}

std::string extract_mem_id_from_line(const std::string& line) {
    size_t pos = line.find("`mem_");
    if (pos == std::string::npos) return {};
    size_t start = pos + 1;
    size_t end = line.find('`', start);
    if (end == std::string::npos || end <= start + 4) return {};
    return line.substr(start, end - start);
}

std::string default_global_memory_dir() {
    const char* mako_env = std::getenv("MAKO_MEMORY_DIR");
    if (mako_env != nullptr && *mako_env != '\0') {
        return expand_user_path(std::string(mako_env));
    }
    const char* env_dir = std::getenv("CG_HAR_MEMORY_DIR");
    if (env_dir != nullptr && *env_dir != '\0') {
        return expand_user_path(std::string(env_dir));
    }
    std::string home = home_directory();
    if (!home.empty()) {
        return (std::filesystem::path(home) / ".mako" / "memory").string();
    }
    return ".mako/memory";
}

memory_detail::IndexedDoc build_indexed_doc(const MemoryEntry& e) {
    memory_detail::IndexedDoc doc;

    auto add_field = [&](const std::string& text, double weight, bool include_in_dedup) {
        auto toks = tokenize(text, true);
        for (const auto& tok : toks) {
            doc.weighted_tf[tok] += weight;
            doc.weighted_len += weight;
            if (include_in_dedup) {
                doc.dedup_tokens.insert(tok);
            }
        }
    };

    add_field(e.title, 2.0, true);
    add_field(e.content, 1.0, true);
    for (const auto& tag : e.tags) {
        add_field(tag, 1.5, false);
    }
    for (const auto& ent : e.entities) {
        add_field(ent, 2.0, false);
        for (const auto& k : expand_entity_keys(ent)) {
            doc.entity_keys.insert(k);
        }
    }
    if (!e.category.empty()) {
        add_field(e.category, 1.0, false);
    }
    return doc;
}

} // namespace

bool SovereignMemoryStore::open(const std::string& workspace_dir, const std::string& global_dir_override) {
    std::lock_guard<std::mutex> lk(mu_);

    workspace_dir_ = workspace_dir.empty() ? "." : workspace_dir;
    project_dir_   = std::filesystem::path(workspace_dir_) / ".mako" / "memory";

    if (!global_dir_override.empty()) {
        global_dir_ = std::filesystem::path(expand_user_path(global_dir_override));
    } else {
        global_dir_ = std::filesystem::path(default_global_memory_dir());
    }

    std::error_code ec;
    std::filesystem::create_directories(global_dir_, ec);
    if (ec) {
        is_open_ = false;
        return false;
    }
    std::filesystem::create_directories(project_dir_, ec);
    if (ec) {
        is_open_ = false;
        return false;
    }

    entries_.clear();
    index_.clear();
    embeddings_.clear();
    corrupt_lines_ignored_ = 0;

    bool same_dir = false;
    {
        std::error_code ec1, ec2;
        auto cg = std::filesystem::weakly_canonical(global_dir_, ec1);
        auto cp = std::filesystem::weakly_canonical(project_dir_, ec2);
        if (!ec1 && !ec2 && cg == cp) same_dir = true;
    }

    is_open_ = true;

    replay_wal_locked(global_dir_ / "memories.jsonl", MemoryScope::Global);
    if (!same_dir) {
        replay_wal_locked(project_dir_ / "memories.jsonl", MemoryScope::Project);
    }

    bool global_ingested = ingest_markdown_locked(global_dir_ / "MEMORY.md", MemoryScope::Global);
    bool project_ingested = false;
    if (!same_dir) {
        project_ingested = ingest_markdown_locked(project_dir_ / "MEMORY.md", MemoryScope::Project);
    }

    if (global_ingested) {
        regenerate_markdown_locked(MemoryScope::Global);
    }
    if (project_ingested && !same_dir) {
        regenerate_markdown_locked(MemoryScope::Project);
    }

    return true;
}

bool SovereignMemoryStore::is_open() const {
    std::lock_guard<std::mutex> lk(mu_);
    return is_open_;
}

std::string SovereignMemoryStore::global_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return global_dir_.string();
}

std::string SovereignMemoryStore::project_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return project_dir_.string();
}

uint32_t SovereignMemoryStore::corrupt_lines_ignored() const {
    std::lock_guard<std::mutex> lk(mu_);
    return corrupt_lines_ignored_;
}

void SovereignMemoryStore::set_embedding_config(const EmbeddingConfig& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    embedding_cfg_ = cfg;
}

EmbeddingConfig SovereignMemoryStore::embedding_config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return embedding_cfg_;
}

void SovereignMemoryStore::set_embed_fn(EmbedFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    embed_fn_ = std::move(fn);
}

bool SovereignMemoryStore::set_entry_embedding(const std::string& id, std::vector<float> vec) {
    std::lock_guard<std::mutex> lk(mu_);
    if (entries_.find(id) == entries_.end()) return false;
    embeddings_[id] = std::move(vec);
    return true;
}

std::string SovereignMemoryStore::store(MemoryEntry entry, bool* created_new_out) {
    std::vector<float> precomputed_vec;
    {
        EmbeddingConfig cfg_copy;
        EmbedFn fn_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg_copy = embedding_cfg_;
            fn_copy  = embed_fn_;
        }
        if (cfg_copy.enabled) {
            std::string text = entry.title + "\n" + entry.content;
            precomputed_vec = compute_embedding_unlocked(cfg_copy, fn_copy, text);
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    std::string id = store_locked(std::move(entry), created_new_out, true);
    if (!precomputed_vec.empty() && !id.empty()) {
        embeddings_[id] = std::move(precomputed_vec);
    }
    return id;
}

bool SovereignMemoryStore::supersede(const std::string& old_id, MemoryEntry replacement, std::string* new_id_out) {
    std::vector<float> precomputed_vec;
    {
        EmbeddingConfig cfg_copy;
        EmbedFn fn_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg_copy = embedding_cfg_;
            fn_copy  = embed_fn_;
        }
        if (cfg_copy.enabled) {
            std::string text = replacement.title + "\n" + replacement.content;
            precomputed_vec = compute_embedding_unlocked(cfg_copy, fn_copy, text);
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    auto it = entries_.find(old_id);
    if (it == entries_.end() || !it->second.is_active()) {
        return false;
    }

    MemoryEntry& old_entry = it->second;
    const int64_t now = now_ms();

    replacement.scope = old_entry.scope;
    if (trim(replacement.category).empty()) {
        replacement.category = old_entry.category;
    }
    if (replacement.entities.empty() && !old_entry.entities.empty()) {
        replacement.entities = old_entry.entities;
    }
    if (replacement.tags.empty() && !old_entry.tags.empty()) {
        replacement.tags = old_entry.tags;
    }
    if (replacement.title.empty()) {
        replacement.title = replacement.content.empty() ? old_entry.title : replacement.content;
    }
    normalize_entry_fields(replacement, now);
    replacement.id             = generate_unique_id_locked(replacement, now);
    replacement.created_at_ms  = now;
    replacement.valid_from_ms  = now;
    replacement.valid_until_ms = 0;
    replacement.superseded_by.clear();

    old_entry.valid_until_ms = now;
    old_entry.superseded_by  = replacement.id;

    const std::string new_id = replacement.id;
    entries_[new_id] = replacement;
    index_[new_id]   = build_indexed_doc(entries_[new_id]);
    if (!precomputed_vec.empty()) {
        embeddings_[new_id] = std::move(precomputed_vec);
    }

    if (is_open_) {
        Json rec = Json::object();
        rec["op"]             = "supersede";
        rec["old_id"]         = old_id;
        rec["valid_until_ms"] = now;
        rec["superseded_by"]  = new_id;
        rec["replacement"]    = entry_to_json(entries_[new_id]);
        append_jsonl_line(wal_path_for(old_entry.scope), rec.dump());
        regenerate_markdown_locked(old_entry.scope);
    }

    if (new_id_out != nullptr) {
        *new_id_out = new_id;
    }
    return true;
}

bool SovereignMemoryStore::forget(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end() || !it->second.is_active()) {
        return false;
    }
    const int64_t now = now_ms();
    it->second.valid_until_ms = now;

    if (is_open_) {
        Json rec = Json::object();
        rec["op"]             = "forget";
        rec["id"]             = id;
        rec["valid_until_ms"] = now;
        append_jsonl_line(wal_path_for(it->second.scope), rec.dump());
        regenerate_markdown_locked(it->second.scope);
    }
    return true;
}

bool SovereignMemoryStore::set_pinned(const std::string& id, bool pinned) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    it->second.pinned = pinned;

    if (is_open_) {
        Json rec = Json::object();
        rec["op"]            = "pin";
        rec["id"]            = id;
        rec["pinned"]        = pinned;
        rec["updated_at_ms"] = now_ms();
        append_jsonl_line(wal_path_for(it->second.scope), rec.dump());
        regenerate_markdown_locked(it->second.scope);
    }
    return true;
}

bool SovereignMemoryStore::get_entry(const std::string& id, MemoryEntry& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    out = it->second;
    return true;
}

std::vector<RecallHit> SovereignMemoryStore::recall(const RecallQuery& q) const {
    std::vector<float> query_vec;
    if (!q.text.empty()) {
        EmbeddingConfig cfg_copy;
        EmbedFn fn_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg_copy = embedding_cfg_;
            fn_copy  = embed_fn_;
        }
        if (cfg_copy.enabled) {
            query_vec = compute_embedding_unlocked(cfg_copy, fn_copy, q.text);
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    return recall_locked(q, query_vec);
}

MemoryStats SovereignMemoryStore::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    MemoryStats st;
    for (const auto& [id, e] : entries_) {
        if (e.is_active()) {
            if (e.scope == MemoryScope::Global) ++st.global_active;
            else ++st.project_active;
            if (e.pinned) ++st.pinned_total;
        } else {
            ++st.superseded_total;
        }
    }
    return st;
}

std::vector<MemoryEntry> SovereignMemoryStore::list_entries(bool include_historical) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<MemoryEntry> out;
    out.reserve(entries_.size());
    for (const auto& [id, e] : entries_) {
        if (!include_historical && !e.is_active()) continue;
        out.push_back(e);
    }
    std::sort(out.begin(), out.end(), [](const MemoryEntry& a, const MemoryEntry& b) {
        if (a.scope != b.scope) {
            return static_cast<uint8_t>(a.scope) < static_cast<uint8_t>(b.scope);
        }
        if (a.category != b.category) return a.category < b.category;
        if (a.created_at_ms != b.created_at_ms) return a.created_at_ms < b.created_at_ms;
        return a.id < b.id;
    });
    return out;
}

std::vector<float> SovereignMemoryStore::compute_embedding_unlocked(const EmbeddingConfig& cfg,
                                                                    const EmbedFn& fn,
                                                                    const std::string& text) {
    if (!cfg.enabled || text.empty()) return {};
    if (fn) return fn(text);
    return fetch_embedding_http(cfg, text);
}

void SovereignMemoryStore::normalize_entry_fields(MemoryEntry& e, int64_t now) {
    e.category = to_lower_ascii(trim(e.category));
    if (e.category.empty()) e.category = "general";

    e.title   = trim(e.title);
    e.content = trim(e.content);
    if (e.title.empty() && !e.content.empty()) {
        e.title = sanitize_single_line(e.content);
    }
    if (e.content.empty() && !e.title.empty()) {
        e.content = e.title;
    }
    e.title = truncate_utf8(sanitize_single_line(e.title), 120);

    e.tags       = dedup_strings(e.tags);
    e.entities   = dedup_strings(e.entities);
    e.confidence = std::clamp(e.confidence, 0.0, 1.0);

    if (e.created_at_ms <= 0) e.created_at_ms = now;
    if (e.valid_from_ms <= 0) e.valid_from_ms = e.created_at_ms;
}

std::string SovereignMemoryStore::generate_unique_id_locked(const MemoryEntry& e, int64_t now) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint64_t seq = id_seq_.fetch_add(1, std::memory_order_relaxed);
        std::string seed = std::to_string(now) + "|" + std::to_string(seq) + "|" +
                           memory_scope_name(e.scope) + "|" + e.category + "|" +
                           e.title + "|" + e.content + "|" + std::to_string(attempt);
        std::string cand = "mem_" + Sha256::hash_hex(seed, 12);
        if (entries_.find(cand) == entries_.end()) {
            return cand;
        }
    }
    return "mem_" + Sha256::hash_hex(std::to_string(now) + "_" + std::to_string(entries_.size()), 16);
}

std::string SovereignMemoryStore::find_duplicate_locked(const MemoryEntry& cand,
                                                        const memory_detail::IndexedDoc& cand_doc) const {
    const std::string cand_exact =
        to_lower_ascii(sanitize_single_line(cand.title + " " + cand.content));

    std::string best_id;
    double best_sim = 0.0;

    for (const auto& [id, existing] : entries_) {
        if (!existing.is_active()) continue;
        if (existing.scope != cand.scope) continue;
        if (existing.category != cand.category) continue;

        const std::string ex_exact = to_lower_ascii(
            sanitize_single_line(existing.title + " " + existing.content));
        if (ex_exact == cand_exact) {
            return id;
        }

        auto idx_it = index_.find(id);
        if (idx_it == index_.end()) continue;
        if (cand_doc.dedup_tokens.empty() || idx_it->second.dedup_tokens.empty()) continue;

        double sim = jaccard_similarity(cand_doc.dedup_tokens, idx_it->second.dedup_tokens);
        if (sim >= kDedupJaccardMin && sim > best_sim) {
            best_sim = sim;
            best_id  = id;
        }
    }
    return best_id;
}

std::string SovereignMemoryStore::store_locked(MemoryEntry entry, bool* created_new_out, bool regen_markdown) {
    const int64_t now = now_ms();
    normalize_entry_fields(entry, now);
    memory_detail::IndexedDoc cand_doc = build_indexed_doc(entry);

    std::string dup_id = find_duplicate_locked(entry, cand_doc);
    if (!dup_id.empty()) {
        MemoryEntry& existing = entries_[dup_id];
        bool changed = false;

        if (!entry.content.empty() && entry.content != existing.content) {
            existing.content = entry.content;
            changed = true;
        }
        if (!entry.title.empty() && entry.title != existing.title) {
            existing.title = entry.title;
            changed = true;
        }
        size_t prev_tags = existing.tags.size();
        merge_unique_strings(existing.tags, entry.tags);
        if (existing.tags.size() != prev_tags) changed = true;

        size_t prev_ents = existing.entities.size();
        merge_unique_strings(existing.entities, entry.entities);
        if (existing.entities.size() != prev_ents) changed = true;

        if (entry.pinned && !existing.pinned) {
            existing.pinned = true;
            changed = true;
        }
        if (entry.confidence > existing.confidence) {
            existing.confidence = entry.confidence;
            changed = true;
        }
        if (!entry.source_model.empty() && entry.source_model != existing.source_model) {
            existing.source_model = entry.source_model;
            changed = true;
        }
        if (!entry.source_commit.empty() && entry.source_commit != existing.source_commit) {
            existing.source_commit = entry.source_commit;
            changed = true;
        }

        existing.valid_from_ms    = now;
        existing.last_accessed_ms = now;
        index_[dup_id]            = build_indexed_doc(existing);

        if (is_open_ && changed) {
            Json rec = Json::object();
            rec["op"]    = "store";
            rec["entry"] = entry_to_json(existing);
            append_jsonl_line(wal_path_for(existing.scope), rec.dump());
            if (regen_markdown) {
                regenerate_markdown_locked(existing.scope);
            }
        }
        if (created_new_out != nullptr) *created_new_out = false;
        return dup_id;
    }

    if (entry.id.empty() || entries_.find(entry.id) != entries_.end()) {
        entry.id = generate_unique_id_locked(entry, now);
    }
    entry.valid_until_ms = 0;
    entry.superseded_by.clear();

    const std::string id = entry.id;
    entries_[id] = std::move(entry);
    index_[id]   = std::move(cand_doc);

    if (is_open_) {
        Json rec = Json::object();
        rec["op"]    = "store";
        rec["entry"] = entry_to_json(entries_[id]);
        append_jsonl_line(wal_path_for(entries_[id].scope), rec.dump());
        if (regen_markdown) {
            regenerate_markdown_locked(entries_[id].scope);
        }
    }

    if (created_new_out != nullptr) *created_new_out = true;
    return id;
}

void SovereignMemoryStore::replay_wal_locked(const std::filesystem::path& wal_file, MemoryScope scope_hint) {
    std::error_code ec;
    if (!std::filesystem::exists(wal_file, ec) || ec) return;

    std::ifstream in(wal_file);
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        std::string trimmed = trim(line);
        if (trimmed.empty()) continue;

        Json rec;
        if (!Json::try_parse(trimmed, rec) || !rec.is_object()) {
            ++corrupt_lines_ignored_;
            continue;
        }

        std::string op = rec.get("op").as_str();
        if (op == "store" && rec.has("entry")) {
            MemoryEntry e;
            if (entry_from_json(rec.get("entry"), e)) {
                const std::string eid = e.id;
                entries_[eid] = std::move(e);
                index_[eid]   = build_indexed_doc(entries_[eid]);
            } else {
                ++corrupt_lines_ignored_;
            }
        } else if (op == "supersede") {
            std::string old_id = rec.get("old_id").as_str();
            std::string sup_by = rec.get("superseded_by").as_str();
            int64_t until_ms   = rec.get("valid_until_ms").as_int(0);
            auto it = entries_.find(old_id);
            if (it != entries_.end()) {
                it->second.valid_until_ms = until_ms;
                it->second.superseded_by  = sup_by;
            }
            if (rec.has("replacement")) {
                MemoryEntry repl;
                if (entry_from_json(rec.get("replacement"), repl)) {
                    const std::string rid = repl.id;
                    entries_[rid] = std::move(repl);
                    index_[rid]   = build_indexed_doc(entries_[rid]);
                }
            }
        } else if (op == "forget") {
            std::string id   = rec.get("id").as_str();
            int64_t until_ms = rec.get("valid_until_ms").as_int(0);
            auto it = entries_.find(id);
            if (it != entries_.end()) {
                it->second.valid_until_ms = (until_ms > 0) ? until_ms : now_ms();
            }
        } else if (op == "pin") {
            std::string id = rec.get("id").as_str();
            bool pinned    = rec.get("pinned").as_bool(false);
            auto it = entries_.find(id);
            if (it != entries_.end()) {
                it->second.pinned = pinned;
            }
        } else if (op.empty() && rec.has("id") && rec.has("content")) {
            MemoryEntry e;
            if (entry_from_json(rec, e)) {
                if (!rec.has("scope")) e.scope = scope_hint;
                const std::string eid = e.id;
                entries_[eid] = std::move(e);
                index_[eid]   = build_indexed_doc(entries_[eid]);
            } else {
                ++corrupt_lines_ignored_;
            }
        } else {
            ++corrupt_lines_ignored_;
        }
    }
}

bool SovereignMemoryStore::ingest_markdown_locked(const std::filesystem::path& md_file, MemoryScope scope) {
    std::error_code ec;
    if (!std::filesystem::exists(md_file, ec) || ec) return false;

    std::ifstream in(md_file);
    if (!in.is_open()) return false;

    std::string current_category = "manual";
    bool in_history = false;
    bool any_ingested = false;

    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;

        if (t.rfind("## ", 0) == 0) {
            std::string heading = trim(t.substr(3));
            std::string lower_h = to_lower_ascii(heading);
            if (lower_h.find("superseded") != std::string::npos ||
                lower_h.find("history") != std::string::npos ||
                lower_h.find("forgotten") != std::string::npos ||
                lower_h.find("archived") != std::string::npos) {
                in_history = true;
            } else {
                in_history = false;
                current_category = lower_h.empty() ? "manual" : lower_h;
            }
            continue;
        }

        if (in_history) continue;
        if (!(t.rfind("- ", 0) == 0 || t.rfind("* ", 0) == 0)) continue;

        std::string body = trim(t.substr(2));
        if (body.empty() || body.rfind("~~", 0) == 0) continue;

        std::string existing_id = extract_mem_id_from_line(body);
        if (!existing_id.empty() && entries_.find(existing_id) != entries_.end()) {
            continue;
        }

        bool pinned = false;
        auto strip_marker = [&](const std::string& marker) {
            size_t pos = body.find(marker);
            if (pos != std::string::npos) {
                pinned = true;
                body.erase(pos, marker.size());
                body = trim(body);
            }
        };
        strip_marker("**[pinned]**");
        strip_marker("[pinned]");
        strip_marker("[PINNED]");

        if (body.empty()) continue;

        std::string title;
        std::string content = body;
        if (body.rfind("**", 0) == 0) {
            size_t close = body.find("**", 2);
            if (close != std::string::npos && close > 2) {
                title = trim(body.substr(2, close - 2));
                std::string rest = trim(body.substr(close + 2));
                if (!rest.empty() && (rest[0] == ':' || rest[0] == '-')) {
                    rest = trim(rest.substr(1));
                }
                if (!rest.empty()) content = rest;
            }
        }
        if (title.empty()) {
            title = truncate_utf8(content, 100);
        }

        MemoryEntry e;
        e.scope        = scope;
        e.layer        = MemoryLayer::Semantic;
        e.category     = current_category;
        e.title        = title;
        e.content      = content;
        e.pinned       = pinned;
        e.confidence   = 0.95;
        e.source_model = "human";
        e.tags         = {"manual"};

        bool created = false;
        store_locked(std::move(e), &created, false);
        if (created) any_ingested = true;
    }
    return any_ingested;
}

void SovereignMemoryStore::regenerate_markdown_locked(MemoryScope scope) const {
    if (!is_open_) return;

    std::map<std::string, std::vector<const MemoryEntry*>> active_by_cat;
    std::vector<const MemoryEntry*> historical;

    for (const auto& [id, e] : entries_) {
        if (e.scope != scope) continue;
        if (e.is_active()) {
            active_by_cat[e.category].push_back(&e);
        } else {
            historical.push_back(&e);
        }
    }

    for (auto& [cat, vec] : active_by_cat) {
        std::sort(vec.begin(), vec.end(), [](const MemoryEntry* a, const MemoryEntry* b) {
            if (a->pinned != b->pinned) return a->pinned > b->pinned;
            if (a->created_at_ms != b->created_at_ms) return a->created_at_ms < b->created_at_ms;
            return a->id < b->id;
        });
    }
    std::sort(historical.begin(), historical.end(), [](const MemoryEntry* a, const MemoryEntry* b) {
        if (a->valid_until_ms != b->valid_until_ms) return a->valid_until_ms > b->valid_until_ms;
        return a->id < b->id;
    });

    std::ostringstream os;
    os << "# Sovereign Memory ("
       << (scope == MemoryScope::Global ? "Global" : "Project") << ")\n";
    os << "<!-- Auto-generated from memories.jsonl. Hand-edited bullets under any `## <category>` section are ingested on reload. -->\n\n";

    if (active_by_cat.empty()) {
        os << "_No active memories recorded yet._\n";
    } else {
        for (const auto& [cat, vec] : active_by_cat) {
            os << "## " << cat << "\n";
            for (const MemoryEntry* e : vec) {
                os << "- ";
                if (e->pinned) os << "**[pinned]** ";
                os << "`" << e->id << "` **" << sanitize_single_line(e->title) << "**: "
                   << sanitize_single_line(e->content);

                std::vector<std::string> meta;
                if (!e->tags.empty()) {
                    std::string t = "tags: ";
                    for (size_t i = 0; i < e->tags.size(); ++i) {
                        if (i > 0) t += ", ";
                        t += e->tags[i];
                    }
                    meta.push_back(std::move(t));
                }
                if (!e->entities.empty()) {
                    std::string ent = "entities: ";
                    for (size_t i = 0; i < e->entities.size(); ++i) {
                        if (i > 0) ent += ", ";
                        ent += e->entities[i];
                    }
                    meta.push_back(std::move(ent));
                }
                if (!e->source_model.empty()) {
                    meta.push_back("model: " + e->source_model);
                }
                if (!e->source_commit.empty()) {
                    meta.push_back("commit: " + e->source_commit);
                }
                if (!meta.empty()) {
                    os << " _(";
                    for (size_t i = 0; i < meta.size(); ++i) {
                        if (i > 0) os << " | ";
                        os << meta[i];
                    }
                    os << ")_";
                }
                os << "\n";
            }
            os << "\n";
        }
    }

    if (!historical.empty()) {
        os << "## Superseded History\n";
        for (const MemoryEntry* e : historical) {
            os << "- ~~`" << e->id << "`~~ **" << sanitize_single_line(e->title) << "**";
            if (!e->superseded_by.empty()) {
                os << " -> superseded by `" << e->superseded_by << "`";
            } else {
                os << " -> forgotten";
            }
            if (e->valid_until_ms > 0) {
                os << " (valid_until: " << format_iso8601_utc(e->valid_until_ms) << ")";
            }
            os << "\n";
        }
    }

    ledger_detail::atomic_write_file(markdown_path_for(scope), os.str());
}

std::vector<RecallHit> SovereignMemoryStore::recall_locked(const RecallQuery& q,
                                                           const std::vector<float>& query_vec) const {
    const std::string cat_filter = to_lower_ascii(trim(q.category_filter));

    std::vector<const MemoryEntry*> candidates;
    candidates.reserve(entries_.size());
    double total_doc_len = 0.0;

    for (const auto& [id, e] : entries_) {
        if (!q.include_historical && !e.is_active()) continue;
        if (e.scope == MemoryScope::Global && !q.include_global) continue;
        if (e.scope == MemoryScope::Project && !q.include_project) continue;
        if (!cat_filter.empty() && e.category != cat_filter) continue;
        candidates.push_back(&e);
        auto it = index_.find(id);
        if (it != index_.end()) {
            total_doc_len += it->second.weighted_len;
        }
    }

    if (candidates.empty()) return {};

    const size_t N = candidates.size();
    const double avgdl = (total_doc_len > 0.0) ? (total_doc_len / static_cast<double>(N)) : 1.0;

    std::vector<std::string> q_tokens = tokenize(q.text, true);
    std::unordered_map<std::string, size_t> q_term_freq;
    for (const auto& tok : q_tokens) {
        q_term_freq[tok] += 1;
    }

    std::unordered_map<std::string, size_t> df_map;
    if (!q_term_freq.empty()) {
        for (const MemoryEntry* e : candidates) {
            auto idx_it = index_.find(e->id);
            if (idx_it == index_.end()) continue;
            for (const auto& [qtok, _] : q_term_freq) {
                if (idx_it->second.weighted_tf.find(qtok) != idx_it->second.weighted_tf.end()) {
                    df_map[qtok] += 1;
                }
            }
        }
    }

    std::unordered_set<std::string> seed_entities;
    for (const auto& f : q.active_files) {
        for (const auto& k : expand_entity_keys(f)) {
            seed_entities.insert(k);
        }
    }

    const std::string q_lower = to_lower_ascii(q.text);
    if (!q_lower.empty()) {
        for (const MemoryEntry* e : candidates) {
            auto idx_it = index_.find(e->id);
            if (idx_it == index_.end()) continue;
            for (const auto& ent_key : idx_it->second.entity_keys) {
                if (ent_key.size() >= 3 && q_lower.find(ent_key) != std::string::npos) {
                    seed_entities.insert(ent_key);
                }
            }
        }
    }

    std::unordered_set<std::string> hop1_entities;
    std::unordered_map<std::string, size_t> direct_entity_hits;
    if (!seed_entities.empty()) {
        for (const MemoryEntry* e : candidates) {
            auto idx_it = index_.find(e->id);
            if (idx_it == index_.end()) continue;
            size_t hits = 0;
            for (const auto& ek : idx_it->second.entity_keys) {
                if (seed_entities.find(ek) != seed_entities.end()) {
                    ++hits;
                }
            }
            if (hits > 0) {
                direct_entity_hits[e->id] = hits;
                for (const auto& ek : idx_it->second.entity_keys) {
                    if (seed_entities.find(ek) == seed_entities.end()) {
                        hop1_entities.insert(ek);
                    }
                }
            }
        }
    }

    const int64_t now = now_ms();
    const bool has_signal_query = !q_term_freq.empty() || !seed_entities.empty() || !query_vec.empty();

    std::vector<RecallHit> results;
    results.reserve(candidates.size());

    for (const MemoryEntry* e : candidates) {
        auto idx_it = index_.find(e->id);
        const memory_detail::IndexedDoc* doc = (idx_it != index_.end()) ? &idx_it->second : nullptr;

        double bm25 = 0.0;
        if (doc != nullptr && !q_term_freq.empty()) {
            const double dl = doc->weighted_len > 0.0 ? doc->weighted_len : 1.0;
            const double norm_len = 1.0 - kBm25B + kBm25B * (dl / avgdl);
            for (const auto& [qtok, qf] : q_term_freq) {
                auto tf_it = doc->weighted_tf.find(qtok);
                if (tf_it == doc->weighted_tf.end()) continue;
                const double tf = tf_it->second;
                const double df = static_cast<double>(df_map[qtok]);
                const double idf = std::log(1.0 + (static_cast<double>(N) - df + 0.5) / (df + 0.5));
                const double term_score = idf * (tf * (kBm25K1 + 1.0)) / (tf + kBm25K1 * norm_len);
                bm25 += term_score * (1.0 + 0.25 * static_cast<double>(qf - 1));
            }
        }

        double entity_direct_boost = 0.0;
        double entity_hop1_boost   = 0.0;
        auto dh_it = direct_entity_hits.find(e->id);
        if (dh_it != direct_entity_hits.end()) {
            entity_direct_boost = std::min(5.0, 2.5 * static_cast<double>(dh_it->second));
        }
        if (doc != nullptr && !hop1_entities.empty()) {
            size_t hop1_hits = 0;
            for (const auto& ek : doc->entity_keys) {
                if (hop1_entities.find(ek) != hop1_entities.end()) {
                    ++hop1_hits;
                }
            }
            if (hop1_hits > 0 && dh_it == direct_entity_hits.end()) {
                entity_hop1_boost = std::min(2.5, 1.35 * static_cast<double>(hop1_hits));
            } else if (hop1_hits > 0) {
                entity_hop1_boost = std::min(0.75, 0.35 * static_cast<double>(hop1_hits));
            }
        }

        double vec_boost = 0.0;
        if (!query_vec.empty()) {
            auto emb_it = embeddings_.find(e->id);
            if (emb_it != embeddings_.end()) {
                double sim = cosine_similarity(query_vec, emb_it->second);
                if (sim > 0.15) {
                    vec_boost = sim * 4.0;
                }
            }
        }

        const double relevance = bm25 + entity_direct_boost + entity_hop1_boost + vec_boost;
        if (has_signal_query && relevance <= 0.0) {
            continue;
        }

        const int64_t ref_ts = std::max(e->valid_from_ms, e->created_at_ms);
        double age_days = 0.0;
        if (ref_ts > 0 && now > ref_ts) {
            age_days = static_cast<double>(now - ref_ts) / 86400000.0;
        }
        const double recency_factor = 1.0 / (1.0 + age_days / 90.0);
        const double conf_factor    = 0.5 + 0.5 * std::clamp(e->confidence, 0.0, 1.0);
        const double pin_factor     = e->pinned ? 1.15 : 1.0;
        const double active_factor  = e->is_active() ? 1.0 : 0.85;

        const double base_score = has_signal_query ? relevance : 1.0;
        const double final_score = base_score * conf_factor * (0.75 + 0.25 * recency_factor) *
                                   pin_factor * active_factor;

        std::string reason;
        auto add_reason = [&](const char* r) {
            if (!reason.empty()) reason.push_back('+');
            reason += r;
        };
        if (bm25 > 0.0)                add_reason("bm25");
        if (entity_direct_boost > 0.0) add_reason("entity_direct");
        if (entity_hop1_boost > 0.0)   add_reason("entity_graph_1hop");
        if (vec_boost > 0.0)           add_reason("vector");
        if (e->pinned)                 add_reason("pinned");
        if (!e->is_active())           add_reason("historical");
        if (reason.empty())            reason = "browse";

        RecallHit hit;
        hit.entry        = *e;
        hit.score        = final_score;
        hit.match_reason = std::move(reason);
        results.push_back(std::move(hit));
    }

    std::sort(results.begin(), results.end(), [](const RecallHit& a, const RecallHit& b) {
        if (std::fabs(a.score - b.score) > 1e-9) return a.score > b.score;
        if (a.entry.pinned != b.entry.pinned) return a.entry.pinned > b.entry.pinned;
        if (a.entry.created_at_ms != b.entry.created_at_ms) {
            return a.entry.created_at_ms > b.entry.created_at_ms;
        }
        return a.entry.id < b.entry.id;
    });

    const size_t limit = (q.limit == 0) ? 8 : q.limit;
    if (results.size() > limit) {
        results.resize(limit);
    }

    for (auto& h : results) {
        auto it = entries_.find(h.entry.id);
        if (it != entries_.end()) {
            it->second.access_count += 1;
            it->second.last_accessed_ms = now;
            h.entry.access_count        = it->second.access_count;
            h.entry.last_accessed_ms    = it->second.last_accessed_ms;
        }
    }

    return results;
}

} // namespace wh
