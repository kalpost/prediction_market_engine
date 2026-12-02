#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <future>
#include <iomanip>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "orderbook.hpp"

namespace poly_us {

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::map<std::string, JsonValue> obj_val;

    bool is_null() const { return type == Type::Null; }
    bool is_object() const { return type == Type::Object; }
    bool is_array() const { return type == Type::Array; }

    const JsonValue* get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj_val.find(key);
        return (it != obj_val.end()) ? &it->second : nullptr;
    }

    std::string get_string(const std::string& key, const std::string& def = "") const {
        const auto* v = get(key);
        if (!v) return def;
        if (v->type == Type::String) return v->str_val;
        return def;
    }

    double get_number_or_string_double(const std::string& key, double def = 0.0) const {
        const auto* v = get(key);
        if (!v) return def;
        if (v->type == Type::Number) return v->num_val;
        if (v->type == Type::String && !v->str_val.empty()) {
            try { return std::stod(v->str_val); } catch (...) { return def; }
        }
        return def;
    }

    std::optional<double> get_amount_value(const std::string& key) const {
        const auto* v = get(key);
        if (!v || v->is_null()) return std::nullopt;
        if (v->type == Type::Number) return v->num_val;
        if (v->type == Type::String && !v->str_val.empty()) {
            try { return std::stod(v->str_val); } catch (...) { return std::nullopt; }
        }
        if (v->type == Type::Object) {
            const auto* val_node = v->get("value");
            if (val_node && val_node->type == Type::String && !val_node->str_val.empty()) {
                try { return std::stod(val_node->str_val); } catch (...) { return std::nullopt; }
            }
            if (val_node && val_node->type == Type::Number) return val_node->num_val;
        }
        return std::nullopt;
    }
};

class MiniJsonParser {
public:
    static JsonValue parse(const std::string& src) {
        std::size_t pos = 0;
        return parse_value(src, pos);
    }

private:
    static void skip_ws(const std::string& s, std::size_t& p) {
        while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
    }

    static JsonValue parse_value(const std::string& s, std::size_t& p) {
        skip_ws(s, p);
        if (p >= s.size()) return JsonValue{};
        const char c = s[p];
        if (c == '{') return parse_object(s, p);
        if (c == '[') return parse_array(s, p);
        if (c == '"') return parse_string_val(s, p);
        if (c == 't' || c == 'f') return parse_bool(s, p);
        if (c == 'n') return parse_null(s, p);
        return parse_number(s, p);
    }

    static std::string parse_raw_string(const std::string& s, std::size_t& p) {
        if (s[p] == '"') ++p;
        std::string out;
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') break;
            if (c == '\\' && p < s.size()) {
                char esc = s[p++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    static JsonValue parse_string_val(const std::string& s, std::size_t& p) {
        JsonValue v;
        v.type = JsonValue::Type::String;
        v.str_val = parse_raw_string(s, p);
        return v;
    }

    static JsonValue parse_object(const std::string& s, std::size_t& p) {
        JsonValue v;
        v.type = JsonValue::Type::Object;
        ++p;
        skip_ws(s, p);
        if (p < s.size() && s[p] == '}') { ++p; return v; }
        while (p < s.size()) {
            skip_ws(s, p);
            if (p >= s.size() || s[p] != '"') break;
            std::string key = parse_raw_string(s, p);
            skip_ws(s, p);
            if (p < s.size() && s[p] == ':') ++p;
            v.obj_val[key] = parse_value(s, p);
            skip_ws(s, p);
            if (p < s.size() && s[p] == ',') { ++p; continue; }
            if (p < s.size() && s[p] == '}') { ++p; break; }
            break;
        }
        return v;
    }

    static JsonValue parse_array(const std::string& s, std::size_t& p) {
        JsonValue v;
        v.type = JsonValue::Type::Array;
        ++p;
        skip_ws(s, p);
        if (p < s.size() && s[p] == ']') { ++p; return v; }
        while (p < s.size()) {
            v.arr_val.push_back(parse_value(s, p));
            skip_ws(s, p);
            if (p < s.size() && s[p] == ',') { ++p; continue; }
            if (p < s.size() && s[p] == ']') { ++p; break; }
            break;
        }
        return v;
    }

    static JsonValue parse_bool(const std::string& s, std::size_t& p) {
        JsonValue v;
        v.type = JsonValue::Type::Bool;
        if (s.compare(p, 4, "true") == 0) { v.bool_val = true; p += 4; }
        else if (s.compare(p, 5, "false") == 0) { v.bool_val = false; p += 5; }
        return v;
    }

    static JsonValue parse_null(const std::string& s, std::size_t& p) {
        if (s.compare(p, 4, "null") == 0) p += 4;
        return JsonValue{};
    }

    static JsonValue parse_number(const std::string& s, std::size_t& p) {
        JsonValue v;
        v.type = JsonValue::Type::Number;
        const std::size_t start = p;
        if (p < s.size() && (s[p] == '-' || s[p] == '+')) ++p;
        while (p < s.size() && (std::isdigit(static_cast<unsigned char>(s[p])) ||
                                s[p] == '.' || s[p] == 'e' || s[p] == 'E' ||
                                s[p] == '+' || s[p] == '-')) {
            ++p;
        }
        try { v.num_val = std::stod(s.substr(start, p - start)); } catch (...) { v.num_val = 0.0; }
        return v;
    }
};

class PolymarketUSPublicClient {
public:
    explicit PolymarketUSPublicClient(std::string gateway_host = "https://gateway.polymarket.us")
        : gateway_host_(std::move(gateway_host)) {}

    // Formats `now + offset_days` as ISO-8601 UTC (`YYYY-MM-DDTHH:MM:SSZ`) for `endDateMin` / `endDateMax`
    static std::string iso8601_utc_offset_days(double offset_days) {
        const auto now = std::chrono::system_clock::now();
        const auto offset_sec = static_cast<std::int64_t>(offset_days * 86400.0);
        const std::time_t target_t =
            std::chrono::system_clock::to_time_t(now) + offset_sec;
        std::tm tm_utc{};
        gmtime_r(&target_t, &tm_utc);
        std::ostringstream oss;
        oss << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%SZ");
        return oss.str();
    }

    static std::optional<MarketBook> parse_book_json(const std::string& json_payload,
                                                     const MarketBook& metadata_template = {}) {
        const JsonValue root = MiniJsonParser::parse(json_payload);
        const JsonValue* md = root.get("marketData");
        if (!md || !md->is_object()) md = &root;

        MarketBook book = metadata_template;
        const std::string slug = md->get_string("marketSlug", book.market_slug);
        if (slug.empty()) return std::nullopt;
        book.market_slug = slug;
        book.state = md->get_string("state", "MARKET_STATE_OPEN");
        book.transact_time = md->get_string("transactTime", "");

        book.bids.clear();
        if (const JsonValue* bids_arr = md->get("bids"); bids_arr && bids_arr->is_array()) {
            for (const auto& entry : bids_arr->arr_val) {
                auto px = entry.get_amount_value("px");
                double qty = entry.get_number_or_string_double("qty", 0.0);
                if (px && *px > 0.0 && qty > 0.0) {
                    book.bids.push_back(PriceLevel{*px, qty});
                }
            }
        }

        book.offers.clear();
        if (const JsonValue* offers_arr = md->get("offers"); offers_arr && offers_arr->is_array()) {
            for (const auto& entry : offers_arr->arr_val) {
                auto px = entry.get_amount_value("px");
                double qty = entry.get_number_or_string_double("qty", 0.0);
                if (px && *px > 0.0 && qty > 0.0) {
                    book.offers.push_back(PriceLevel{*px, qty});
                }
            }
        }

        book.normalize();
        return book;
    }

    static MarketBook parse_market_metadata_node(const JsonValue& m_node,
                                                 const std::string& parent_event_slug = "",
                                                 const std::string& parent_end_date = "") {
        MarketBook b;
        b.market_slug = m_node.get_string("slug", m_node.get_string("marketSlug", ""));
        b.event_slug = m_node.get_string("eventSlug", parent_event_slug);
        b.question = m_node.get_string("question", "");
        b.end_date = m_node.get_string("endDate", m_node.get_string("end_date", parent_end_date));
        b.tick_size = m_node.get_number_or_string_double("orderPriceMinTickSize", 0.01);
        b.min_trade_qty = m_node.get_number_or_string_double("minimumTradeQty", 1.0);
        b.sports_market_type = m_node.get_string("sportsMarketType", "");
        b.long_participant_id = m_node.get_string("longParticipantId",
                                m_node.get_string("long_participant_id", ""));
        b.explicit_line = m_node.get_amount_value("line");

        if (const JsonValue* apt = m_node.get("assetPriceTerms"); apt && apt->is_object()) {
            const std::string mtype = apt->get_string("marketType", "");
            if (mtype == "ASSET_PRICE_MARKET_TYPE_UP_DOWN") {
                b.asset_terms.market_type = AssetMarketType::UpDown;
            } else if (mtype == "ASSET_PRICE_MARKET_TYPE_ABOVE_BELOW") {
                b.asset_terms.market_type = AssetMarketType::AboveBelow;
            } else if (mtype == "ASSET_PRICE_MARKET_TYPE_RANGE") {
                b.asset_terms.market_type = AssetMarketType::Range;
            } else if (mtype == "ASSET_PRICE_MARKET_TYPE_ONE_TOUCH") {
                b.asset_terms.market_type = AssetMarketType::OneTouch;
            }

            if (const JsonValue* asset_obj = apt->get("asset"); asset_obj && asset_obj->is_object()) {
                b.asset_terms.asset_symbol = asset_obj->get_string("symbol", "");
            }
            b.asset_terms.window_end = apt->get_string("windowEnd", "");
            if (!b.asset_terms.window_end.empty()) {
                b.end_date = b.asset_terms.window_end;
            }
            b.asset_terms.strike = apt->get_amount_value("strike");
            b.asset_terms.range_lower = apt->get_amount_value("rangeLower");
            b.asset_terms.range_upper = apt->get_amount_value("rangeUpper");

            const std::string rkind = apt->get_string("rangeKind", "");
            if (rkind == "ASSET_PRICE_RANGE_KIND_BELOW") {
                b.asset_terms.range_kind = RangeKind::Below;
            } else if (rkind == "ASSET_PRICE_RANGE_KIND_INTERIOR") {
                b.asset_terms.range_kind = RangeKind::Interior;
            } else if (rkind == "ASSET_PRICE_RANGE_KIND_ABOVE") {
                b.asset_terms.range_kind = RangeKind::Above;
            }
        }
        b.infer_product_structure();
        return b;
    }

    std::optional<std::string> http_get(const std::string& path) const {
        const std::string cmd = "curl -sS --fail --max-time 4 \"" + gateway_host_ + path + "\" 2>/dev/null";
        std::unique_ptr<FILE, int(*)(FILE*)> pipe(popen(cmd.c_str(), "r"), pclose);
        if (!pipe) return std::nullopt;

        std::string response;
        char buffer[4096];
        while (std::fgets(buffer, sizeof(buffer), pipe.get()) != nullptr) {
            response += buffer;
        }
        if (response.empty()) return std::nullopt;
        return response;
    }

    std::optional<MarketBook> fetch_live_book(const MarketBook& meta) const {
        auto body = http_get("/v1/markets/" + meta.market_slug + "/book");
        if (!body) return std::nullopt;
        return parse_book_json(*body, meta);
    }

    // High-speed HTTP/2 multiplexed batch fetcher: spawns ONE `curl --parallel` process per chunk
    // writing each JSON response to `/tmp/poly_us_book_<idx>.json` so parallel transfers never interleave.
    std::vector<MarketBook> fetch_live_books_parallel(const std::vector<MarketBook>& metas,
                                                      std::size_t max_concurrency = 64) const {
        std::vector<MarketBook> results;
        results.reserve(metas.size());
        const std::size_t chunk_size = 120;

        for (std::size_t i = 0; i < metas.size(); i += chunk_size) {
            const std::size_t batch_end = std::min(metas.size(), i + chunk_size);
            std::ostringstream cmd;
            cmd << "curl -sS --http2 --parallel --parallel-max " << max_concurrency
                << " --max-time 4";
            for (std::size_t j = i; j < batch_end; ++j) {
                cmd << " -o \"/tmp/poly_us_book_" << j << ".json\" \""
                    << gateway_host_ << "/v1/markets/" << metas[j].market_slug << "/book\"";
            }
            cmd << " 2>/dev/null";
            const int rc = std::system(cmd.str().c_str());
            (void)rc;

            for (std::size_t j = i; j < batch_end; ++j) {
                const std::string tmp_path = "/tmp/poly_us_book_" + std::to_string(j) + ".json";
                FILE* fp = std::fopen(tmp_path.c_str(), "rb");
                if (!fp) continue;
                std::string payload;
                char buf[4096];
                while (std::size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
                    payload.append(buf, n);
                }
                std::fclose(fp);
                std::remove(tmp_path.c_str());

                if (!payload.empty()) {
                    if (auto b = parse_book_json(payload, metas[j])) {
                        results.push_back(std::move(*b));
                    }
                }
            }
        }
        return results;
    }

    std::vector<MarketBook> fetch_live_books_parallel_legacy(const std::vector<MarketBook>& metas,
                                                             std::size_t max_concurrency = 16) const {
        std::vector<MarketBook> results;
        results.reserve(metas.size());

        for (std::size_t i = 0; i < metas.size(); i += max_concurrency) {
            const std::size_t batch_end = std::min(metas.size(), i + max_concurrency);
            std::vector<std::future<std::optional<MarketBook>>> futures;
            futures.reserve(batch_end - i);

            for (std::size_t j = i; j < batch_end; ++j) {
                futures.push_back(std::async(std::launch::async, [this, meta = metas[j]]() {
                    return this->fetch_live_book(meta);
                }));
            }
            for (auto& f : futures) {
                if (auto b = f.get()) {
                    results.push_back(std::move(*b));
                }
            }
        }
        return results;
    }

    std::vector<MarketBook> fetch_event_detail_markets(const std::string& event_slug) const {
        std::vector<MarketBook> out;
        auto body = http_get("/v1/events/slug/" + event_slug);
        if (!body) return out;

        const JsonValue root = MiniJsonParser::parse(*body);
        const JsonValue* ev = root.get("event");
        if (!ev || !ev->is_object()) ev = &root;
        const std::string ev_end_date = ev->get_string("endDate", ev->get_string("end_date", ""));
        const JsonValue* mkts = ev->get("markets");
        if (!mkts || !mkts->is_array()) return out;

        for (const auto& m_node : mkts->arr_val) {
            MarketBook b = parse_market_metadata_node(m_node, event_slug, ev_end_date);
            if (!b.market_slug.empty()) out.push_back(std::move(b));
        }
        return out;
    }

    // Fetches active events settling within `max_days` (using endDateMin/endDateMax + volume24hr sort)
    // and expands each event's full market set via `/v1/events/slug/{slug}`.
    std::vector<MarketBook> fetch_active_events_full(int event_limit = 30,
                                                     double max_days = 14.0,
                                                     std::size_t max_concurrency = 12) const {
        const std::string end_min = iso8601_utc_offset_days(0.0);
        const std::string end_max = iso8601_utc_offset_days(max_days);
        std::string path = "/v1/events?active=true&closed=false&archived=false"
                           "&endDateMin=" + end_min +
                           "&endDateMax=" + end_max +
                           "&limit=" + std::to_string(event_limit);
        std::vector<std::string> event_slugs;
        std::vector<MarketBook> fallback_markets;

        auto body = http_get(path);
        if (!body) return fallback_markets;

        const JsonValue root = MiniJsonParser::parse(*body);
        const JsonValue* arr = root.is_array() ? &root : root.get("events");
        if (!arr || !arr->is_array()) arr = root.get("data");
        if (!arr || !arr->is_array()) return fallback_markets;

        for (const auto& ev : arr->arr_val) {
            const std::string ev_slug = ev.get_string("slug", "");
            const std::string ev_end_date = ev.get_string("endDate", ev.get_string("end_date", ""));
            if (!ev_slug.empty()) {
                event_slugs.push_back(ev_slug);
            }
            if (const JsonValue* mkts = ev.get("markets"); mkts && mkts->is_array()) {
                for (const auto& m_node : mkts->arr_val) {
                    MarketBook b = parse_market_metadata_node(m_node, ev_slug, ev_end_date);
                    if (!b.market_slug.empty()) fallback_markets.push_back(std::move(b));
                }
            }
        }

        std::vector<MarketBook> full_markets;
        for (std::size_t i = 0; i < event_slugs.size(); i += max_concurrency) {
            const std::size_t batch_end = std::min(event_slugs.size(), i + max_concurrency);
            std::vector<std::future<std::vector<MarketBook>>> futures;
            futures.reserve(batch_end - i);

            for (std::size_t j = i; j < batch_end; ++j) {
                futures.push_back(std::async(std::launch::async, [this, slug = event_slugs[j]]() {
                    return this->fetch_event_detail_markets(slug);
                }));
            }
            for (auto& f : futures) {
                auto mkts = f.get();
                full_markets.insert(full_markets.end(),
                                    std::make_move_iterator(mkts.begin()),
                                    std::make_move_iterator(mkts.end()));
            }
        }

        return full_markets.empty() ? fallback_markets : full_markets;
    }

    // Paginated liquid near-term market discovery (`endDateMin`..`endDateMax`, `orderBy=volume24hr`)
    std::vector<MarketBook> fetch_liquid_markets_paginated(
        const std::string& category = "",
        double liquidity_min_usd = 50.0,
        double max_days = 14.0,
        int page_size = 50,
        int max_pages = 3) const {

        const std::string end_min = iso8601_utc_offset_days(0.0);
        const std::string end_max = iso8601_utc_offset_days(max_days);

        std::vector<MarketBook> out;
        for (int page = 0; page < max_pages; ++page) {
            const int offset = page * page_size;
            std::string path = "/v1/markets?active=true&closed=false&archived=false"
                               "&orderBy=volume24hr&orderDirection=desc"
                               "&endDateMin=" + end_min +
                               "&endDateMax=" + end_max +
                               "&liquidityNumMin=" + std::to_string(static_cast<int>(liquidity_min_usd)) +
                               "&limit=" + std::to_string(page_size) +
                               "&offset=" + std::to_string(offset);
            if (!category.empty()) path += "&categories=" + category;

            auto body = http_get(path);
            if (!body) break;

            const JsonValue root = MiniJsonParser::parse(*body);
            const JsonValue* arr = root.is_array() ? &root : root.get("markets");
            if (!arr || !arr->is_array()) arr = root.get("data");
            if (!arr || !arr->is_array() || arr->arr_val.empty()) break;

            for (const auto& item : arr->arr_val) {
                MarketBook b = parse_market_metadata_node(item);
                if (!b.market_slug.empty()) out.push_back(std::move(b));
            }
            if (static_cast<int>(arr->arr_val.size()) < page_size) break;
        }
        return out;
    }

private:
    std::string gateway_host_;
};


class KalshiPublicClient {
public:
    explicit KalshiPublicClient(std::string api_host = "https://external-api.kalshi.com/trade-api/v2")
        : api_host_(std::move(api_host)) {}

    static std::optional<std::string> parse_kalshi_date_yyyymmdd(const std::string& token) {
        // Parses e.g. "26NOV17" at the start of `26NOV17NYKTOR` -> "20261117"
        if (token.size() < 7) return std::nullopt;
        if (!std::isdigit(static_cast<unsigned char>(token[0])) ||
            !std::isdigit(static_cast<unsigned char>(token[1]))) {
            return std::nullopt;
        }
        const std::string yy = token.substr(0, 2);
        std::string mon = token.substr(2, 3);
        for (char& c : mon) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        const std::string dd = token.substr(5, 2);
        if (!std::isdigit(static_cast<unsigned char>(dd[0])) ||
            !std::isdigit(static_cast<unsigned char>(dd[1]))) {
            return std::nullopt;
        }
        static const std::map<std::string, std::string> months = {
            {"JAN", "01"}, {"FEB", "02"}, {"MAR", "03"}, {"APR", "04"},
            {"MAY", "05"}, {"JUN", "06"}, {"JUL", "07"}, {"AUG", "08"},
            {"SEP", "09"}, {"OCT", "10"}, {"NOV", "11"}, {"DEC", "12"}
        };
        auto it = months.find(mon);
        if (it == months.end()) return std::nullopt;
        return "20" + yy + it->second + dd;
    }

    static std::pair<std::string, std::string> split_kalshi_matchup(const std::string& teams_raw) {
        std::string s = teams_raw;
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (s.size() == 6) {
            return {MarketBook::normalize_team_code(s.substr(0, 3)),
                    MarketBook::normalize_team_code(s.substr(3, 3))};
        }
        if (s.size() == 4) {
            return {MarketBook::normalize_team_code(s.substr(0, 2)),
                    MarketBook::normalize_team_code(s.substr(2, 2))};
        }
        if (s.size() == 5) {
            // Known 2-letter Kalshi team codes: KC, GB, SF, TB, NE, NO, NY, LA, LV, SJ, NJ
            static const std::vector<std::string> two_letter = {
                "kc", "gb", "sf", "tb", "ne", "no", "ny", "la", "lv", "sj", "nj"
            };
            const std::string prefix2 = s.substr(0, 2);
            for (const auto& code : two_letter) {
                if (prefix2 == code) {
                    return {MarketBook::normalize_team_code(prefix2),
                            MarketBook::normalize_team_code(s.substr(2, 3))};
                }
            }
            return {MarketBook::normalize_team_code(s.substr(0, 3)),
                    MarketBook::normalize_team_code(s.substr(3, 2))};
        }
        return {"", ""};
    }

    static CanonicalContractKey parse_kalshi_canonical_key(const std::string& ticker,
                                                           std::optional<double> floor_strike = std::nullopt) {
        CanonicalContractKey key;
        const auto parts = MarketBook::split_hyphen(ticker);
        if (parts.size() < 3) return key;

        std::string series = parts[0];
        for (char& c : series) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

        std::string sport;
        CanonicalMarketKind kind = CanonicalMarketKind::None;
        if (series.find("NFL") != std::string::npos) sport = "nfl";
        else if (series.find("NBA") != std::string::npos) sport = "nba";
        else if (series.find("NHL") != std::string::npos) sport = "nhl";
        else if (series.find("NCAAF") != std::string::npos || series.find("CFB") != std::string::npos) sport = "cfb";
        else if (series.find("NCAAB") != std::string::npos || series.find("CBB") != std::string::npos) sport = "cbb";
        if (sport.empty()) return key;

        if (series.find("GAME") != std::string::npos || series.find("WINNER") != std::string::npos) {
            kind = CanonicalMarketKind::GameMoneyline;
        } else if (series.find("SPREAD") != std::string::npos) {
            kind = CanonicalMarketKind::GameSpread;
        } else if (series.find("TOTAL") != std::string::npos || series.find("OU") != std::string::npos) {
            kind = CanonicalMarketKind::GameTotal;
        } else {
            return key;
        }

        const std::string& ev_part = parts[1];
        auto yyyymmdd = parse_kalshi_date_yyyymmdd(ev_part);
        if (!yyyymmdd || ev_part.size() <= 7) return key;

        auto [t1, t2] = split_kalshi_matchup(ev_part.substr(7));
        if (t1.empty() || t2.empty()) return key;
        const std::string matchup = (t1 < t2) ? (t1 + "_" + t2) : (t2 + "_" + t1);

        const std::string& suffix = parts.back();
        key.kind = kind;
        key.sport = sport;
        key.date_yyyymmdd = *yyyymmdd;
        key.matchup_key = matchup;

        if (kind == CanonicalMarketKind::GameMoneyline) {
            key.target_team = MarketBook::normalize_team_code(suffix);
        } else if (kind == CanonicalMarketKind::GameSpread) {
            std::size_t num_pos = 0;
            while (num_pos < suffix.size() && std::isalpha(static_cast<unsigned char>(suffix[num_pos]))) {
                ++num_pos;
            }
            key.target_team = MarketBook::normalize_team_code(suffix.substr(0, num_pos));
            if (floor_strike && *floor_strike > 0.0) {
                key.line_tenths = static_cast<int>(std::llround(*floor_strike * 10.0));
            } else if (num_pos < suffix.size()) {
                try {
                    double v = std::stod(suffix.substr(num_pos));
                    // Kalshi suffix e.g. BAL5 means > 4.5 points if integer
                    if (std::abs(v - std::round(v)) < 1e-6) v -= 0.5;
                    key.line_tenths = static_cast<int>(std::llround(v * 10.0));
                } catch (...) { key.kind = CanonicalMarketKind::None; }
            }
        } else if (kind == CanonicalMarketKind::GameTotal) {
            if (floor_strike && *floor_strike > 0.0) {
                key.line_tenths = static_cast<int>(std::llround(*floor_strike * 10.0));
            } else {
                std::size_t num_pos = 0;
                while (num_pos < suffix.size() && !std::isdigit(static_cast<unsigned char>(suffix[num_pos]))) {
                    ++num_pos;
                }
                if (num_pos < suffix.size()) {
                    try {
                        double v = std::stod(suffix.substr(num_pos));
                        // Kalshi integer suffix e.g. `-227` means 227 or more points (> 226.5), matching `-226pt5`!
                        // Wait: if Polymarket US is `226pt5` (> 226.5) and Kalshi is `-227` (>= 227 = > 226.5),
                        // then for integer NBA/NFL scores, `>= 227` and `> 226.5` ARE IDENTICAL!
                        if (std::abs(v - std::round(v)) < 1e-6) v -= 0.5;
                        key.line_tenths = static_cast<int>(std::llround(v * 10.0));
                    } catch (...) { key.kind = CanonicalMarketKind::None; }
                }
            }
        }
        return key;
    }

    // Converts Kalshi reciprocal bid-only response (`orderbook_fp.yes_dollars` & `no_dollars` or `orderbook.yes`/`no`)
    // into standard `MarketBook` with YES `bids` (descending) and synthetic YES `offers` (`1.00 - no_bid`, ascending).
    static std::optional<MarketBook> parse_kalshi_orderbook_json(const std::string& json_payload,
                                                                 const MarketBook& meta_template) {
        const JsonValue root = MiniJsonParser::parse(json_payload);
        MarketBook book = meta_template;
        book.venue = ExchangeVenue::Kalshi;

        const JsonValue* ob_fp = root.get("orderbook_fp");
        const JsonValue* ob_legacy = root.get("orderbook");
        const JsonValue* container = (ob_fp && ob_fp->is_object()) ? ob_fp
                                   : ((ob_legacy && ob_legacy->is_object()) ? ob_legacy : &root);

        book.bids.clear();
        book.offers.clear();

        auto parse_side = [](const JsonValue* arr, bool is_cents, bool to_offers, MarketBook& target) {
            if (!arr || !arr->is_array()) return;
            for (const auto& lvl : arr->arr_val) {
                if (!lvl.is_array() || lvl.arr_val.size() < 2) continue;
                double px = 0.0;
                double qty = 0.0;
                if (lvl.arr_val[0].type == JsonValue::Type::Number) px = lvl.arr_val[0].num_val;
                else if (lvl.arr_val[0].type == JsonValue::Type::String) {
                    try { px = std::stod(lvl.arr_val[0].str_val); } catch (...) {}
                }
                if (lvl.arr_val[1].type == JsonValue::Type::Number) qty = lvl.arr_val[1].num_val;
                else if (lvl.arr_val[1].type == JsonValue::Type::String) {
                    try { qty = std::stod(lvl.arr_val[1].str_val); } catch (...) {}
                }
                if (is_cents) px /= 100.0;
                if (px <= 0.0 || px >= 1.0 || qty <= 0.0) continue;
                if (to_offers) {
                    target.offers.push_back(PriceLevel{1.0 - px, qty});
                } else {
                    target.bids.push_back(PriceLevel{px, qty});
                }
            }
        };

        if (const JsonValue* yd = container->get("yes_dollars")) {
            parse_side(yd, false, false, book);
        } else if (const JsonValue* y_cents = container->get("yes")) {
            parse_side(y_cents, true, false, book);
        }

        if (const JsonValue* nd = container->get("no_dollars")) {
            parse_side(nd, false, true, book);
        } else if (const JsonValue* n_cents = container->get("no")) {
            parse_side(n_cents, true, true, book);
        }

        std::sort(book.bids.begin(), book.bids.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price > b.price; });
        std::sort(book.offers.begin(), book.offers.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price < b.price; });
        return book;
    }

    std::optional<std::string> http_get(const std::string& path) const {
        auto try_host = [](const std::string& host, const std::string& p) -> std::optional<std::string> {
            const std::string cmd = "curl -sS --fail -L -H \"Accept: application/json\" "
                                    "-A \"poly_us_arb/1.0\" --max-time 4 \"" + host + p + "\" 2>/dev/null";
            std::unique_ptr<FILE, int(*)(FILE*)> pipe(popen(cmd.c_str(), "r"), pclose);
            if (!pipe) return std::nullopt;
            std::string response;
            char buffer[4096];
            while (std::fgets(buffer, sizeof(buffer), pipe.get()) != nullptr) {
                response += buffer;
            }
            if (response.empty()) return std::nullopt;
            return response;
        };
        if (auto r1 = try_host(api_host_, path)) return r1;
        return try_host("https://api.elections.kalshi.com/trade-api/v2", path);
    }

    std::vector<MarketBook> fetch_sports_series_markets(double max_days = 7.0) const {
        static const std::vector<std::string> series_list = {
            "KXNFLGAME", "KXNFLSPREAD", "KXNFLTOTAL",
            "KXNBAGAME", "KXNBASPREAD", "KXNBATOTAL",
            "KXNHLGAME", "KXNHLSPREAD", "KXNHLTOTAL"
        };

        std::vector<std::future<std::optional<std::string>>> futs;
        futs.reserve(series_list.size());
        for (const auto& s_ticker : series_list) {
            futs.push_back(std::async(std::launch::async, [this, s_ticker]() {
                return this->http_get("/markets?status=open&limit=200&series_ticker=" + s_ticker);
            }));
        }

        std::vector<MarketBook> metas;
        for (auto& fut : futs) {
            auto body = fut.get();
            if (!body) continue;
            const JsonValue root = MiniJsonParser::parse(*body);
            const JsonValue* mkts = root.get("markets");
            if (!mkts || !mkts->is_array()) continue;

            for (const auto& m : mkts->arr_val) {
                MarketBook b;
                b.venue = ExchangeVenue::Kalshi;
                b.market_slug = m.get_string("ticker", "");
                b.event_slug = m.get_string("event_ticker", "");
                b.question = m.get_string("title", m.get_string("subtitle", ""));
                b.end_date = m.get_string("expected_expiration_time",
                             m.get_string("close_time", m.get_string("expiration_time", "")));
                b.state = "MARKET_STATE_OPEN";
                std::optional<double> floor_strike = m.get_amount_value("floor_strike");
                b.canonical_key = parse_kalshi_canonical_key(b.market_slug, floor_strike);
                if (b.canonical_key.date_yyyymmdd.size() == 8) {
                    b.slug_game_date_iso = b.canonical_key.date_yyyymmdd.substr(0, 4) + "-" +
                                           b.canonical_key.date_yyyymmdd.substr(4, 2) + "-" +
                                           b.canonical_key.date_yyyymmdd.substr(6, 2) + "T23:59:59Z";
                }

                if (!b.market_slug.empty() &&
                    b.canonical_key.kind != CanonicalMarketKind::None &&
                    b.days_to_expiry(max_days) <= max_days + 1.5) {
                    double yes_bid = m.get_number_or_string_double("yes_bid_dollars", -1.0);
                    double yes_ask = m.get_number_or_string_double("yes_ask_dollars", -1.0);
                    if (yes_bid < 0.0 && m.get("yes_bid")) {
                        yes_bid = m.get_number_or_string_double("yes_bid", 0.0) / 100.0;
                    }
                    if (yes_ask < 0.0 && m.get("yes_ask")) {
                        yes_ask = m.get_number_or_string_double("yes_ask", 0.0) / 100.0;
                    }
                    if (yes_bid > 0.0 && yes_bid < 1.0) b.bids.push_back({yes_bid, 100.0});
                    if (yes_ask > 0.0 && yes_ask < 1.0) b.offers.push_back({yes_ask, 100.0});
                    metas.push_back(std::move(b));
                }
            }
        }
        return metas;
    }

    // High-speed HTTP/2 multiplexed Kalshi orderbook fetcher (single `curl --parallel` process per 45 tickers)
    std::vector<MarketBook> fetch_orderbooks_for_matched(const std::vector<MarketBook>& matched_metas,
                                                         std::size_t max_concurrency = 64) const {
        std::vector<MarketBook> out;
        out.reserve(matched_metas.size());
        const std::size_t chunk_size = 120;

        for (std::size_t i = 0; i < matched_metas.size(); i += chunk_size) {
            const std::size_t end_idx = std::min(matched_metas.size(), i + chunk_size);
            std::ostringstream cmd;
            cmd << "curl -sS -L --http2 --parallel --parallel-max " << max_concurrency
                << " -H \"Accept: application/json\" -A \"poly_us_arb/1.0\" --max-time 4";
            for (std::size_t j = i; j < end_idx; ++j) {
                cmd << " -o \"/tmp/kalshi_book_" << j << ".json\" \""
                    << api_host_ << "/markets/" << matched_metas[j].market_slug << "/orderbook\"";
            }
            cmd << " 2>/dev/null";
            const int rc = std::system(cmd.str().c_str());
            (void)rc;

            for (std::size_t j = i; j < end_idx; ++j) {
                const std::string tmp_path = "/tmp/kalshi_book_" + std::to_string(j) + ".json";
                FILE* fp = std::fopen(tmp_path.c_str(), "rb");
                if (!fp) continue;
                std::string payload;
                char buf[4096];
                while (std::size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
                    payload.append(buf, n);
                }
                std::fclose(fp);
                std::remove(tmp_path.c_str());

                if (!payload.empty()) {
                    if (auto b = parse_kalshi_orderbook_json(payload, matched_metas[j])) {
                        out.push_back(std::move(*b));
                    }
                }
            }
        }
        return out;
    }

    std::vector<MarketBook> fetch_orderbooks_for_matched_legacy(const std::vector<MarketBook>& matched_metas,
                                                                std::size_t max_concurrency = 12) const {
        std::vector<MarketBook> out;
        out.reserve(matched_metas.size());
        for (std::size_t i = 0; i < matched_metas.size(); i += max_concurrency) {
            const std::size_t end_idx = std::min(matched_metas.size(), i + max_concurrency);
            std::vector<std::future<std::optional<MarketBook>>> futs;
            for (std::size_t j = i; j < end_idx; ++j) {
                futs.push_back(std::async(std::launch::async, [this, meta = matched_metas[j]]() -> std::optional<MarketBook> {
                    auto body = this->http_get("/markets/" + meta.market_slug + "/orderbook");
                    if (!body) return meta;
                    return parse_kalshi_orderbook_json(*body, meta);
                }));
            }
            for (auto& f : futs) {
                if (auto b = f.get()) out.push_back(std::move(*b));
            }
        }
        return out;
    }

private:
    std::string api_host_;
};

} // namespace poly_us