#pragma once

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <netdb.h>
#include <optional>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>

#include "arbitrage.hpp"
#include "orderbook.hpp"
#include "polymarket_us_client.hpp"

namespace poly_us {

// ---------------------------------------------------------------------------
// .env Loader (supports `KEY = VALUE`, quoted strings, `\n` escapes, and
// multi-line PEM blocks like -----BEGIN PRIVATE KEY----- ... -----END PRIVATE KEY-----)
// ---------------------------------------------------------------------------
inline std::string trim_ws(const std::string& s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

inline std::string unescape_newlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
            out.push_back('\n');
            ++i;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

inline std::map<std::string, std::string> load_dotenv(const std::string& path = ".env") {
    std::map<std::string, std::string> env;
    std::ifstream in(path);
    if (!in.is_open()) return env;

    std::string line;
    bool in_pem = false;
    std::string pem_key_name;
    std::string pem_accum;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (in_pem) {
            pem_accum += "\n" + line;
            if (line.find("-----END ") != std::string::npos) {
                if (!pem_accum.empty() && pem_accum.back() == '"') pem_accum.pop_back();
                env[pem_key_name] = pem_accum;
                in_pem = false;
                pem_key_name.clear();
                pem_accum.clear();
            }
            continue;
        }

        const std::string t = trim_ws(line);
        if (t.empty() || t[0] == '#') continue;

        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;

        std::string k = trim_ws(t.substr(0, eq));
        if (k.rfind("export ", 0) == 0) k = trim_ws(k.substr(7));
        std::string v = trim_ws(t.substr(eq + 1));

        if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                              (v.front() == '\'' && v.back() == '\''))) {
            v = v.substr(1, v.size() - 2);
            env[k] = unescape_newlines(v);
        } else if (v.find("-----BEGIN ") != std::string::npos &&
                   v.find("-----END ") == std::string::npos) {
            if (!v.empty() && (v.front() == '"' || v.front() == '\'')) v.erase(v.begin());
            in_pem = true;
            pem_key_name = k;
            pem_accum = v;
        } else {
            env[k] = unescape_newlines(v);
        }
    }
    return env;
}

struct ApiCredentials {
    std::string poly_key_id;
    std::string poly_secret_key;
    std::string kalshi_key_id;
    std::string kalshi_private_pem;

    static std::string lookup(const std::map<std::string, std::string>& env,
                              const std::vector<std::string>& names) {
        for (const auto& n : names) {
            if (auto it = env.find(n); it != env.end() && !it->second.empty()) {
                return it->second;
            }
            if (const char* sys_v = std::getenv(n.c_str()); sys_v && *sys_v) {
                return std::string(sys_v);
            }
        }
        return "";
    }

    static ApiCredentials load(const std::string& dotenv_path = ".env") {
        auto env = load_dotenv(dotenv_path);
        ApiCredentials creds;
        creds.poly_key_id = lookup(env, {"KEY_ID_POLY", "POLYMARKET_KEY_ID", "PM_KEY_ID"});
        creds.poly_secret_key = lookup(env, {"SECRET_KEY_POLY", "POLYMARKET_SECRET_KEY", "PM_SECRET_KEY"});
        creds.kalshi_key_id = lookup(env, {"KEY_ID_KALSHI", "KALSHI_KEY_ID", "KALSHI_ACCESS_KEY"});
        std::string raw_kalshi = lookup(env, {"PRIVATE_KEY", "KALSHI_PRIVATE_KEY"});

        // Support file path in PRIVATE_KEY (e.g. PRIVATE_KEY=./kalshi.pem)
        if (!raw_kalshi.empty() && raw_kalshi.find("-----BEGIN ") == std::string::npos) {
            std::ifstream pem_file(raw_kalshi);
            if (pem_file.is_open()) {
                std::ostringstream ss;
                ss << pem_file.rdbuf();
                raw_kalshi = ss.str();
            }
        }
        creds.kalshi_private_pem = raw_kalshi;
        return creds;
    }

    bool has_poly() const { return !poly_key_id.empty() && !poly_secret_key.empty(); }
    bool has_kalshi() const { return !kalshi_key_id.empty() && !kalshi_private_pem.empty(); }
};

// ---------------------------------------------------------------------------
// OpenSSL Base64 + Ed25519 / RSA-PSS Signing
// ---------------------------------------------------------------------------
class CryptoSigner {
public:
    static std::string base64_encode(const unsigned char* data, std::size_t len) {
        if (len == 0) return "";
        std::string out(4 * ((len + 2) / 3), '\0');
        const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]),
                                            data, static_cast<int>(len));
        if (written < 0) return "";
        out.resize(static_cast<std::size_t>(written));
        return out;
    }

    static std::vector<unsigned char> base64_decode(const std::string& b64) {
        std::string clean;
        clean.reserve(b64.size());
        for (char c : b64) {
            if (!std::isspace(static_cast<unsigned char>(c))) clean.push_back(c);
        }
        if (clean.empty()) return {};
        std::vector<unsigned char> out((clean.size() * 3) / 4 + 4, 0);
        BIO* bmem = BIO_new_mem_buf(clean.data(), static_cast<int>(clean.size()));
        BIO* b64f = BIO_new(BIO_f_base64());
        BIO_set_flags(b64f, BIO_FLAGS_BASE64_NO_NL);
        bmem = BIO_push(b64f, bmem);
        const int decoded_len = BIO_read(bmem, out.data(), static_cast<int>(out.size()));
        BIO_free_all(bmem);
        if (decoded_len <= 0) return {};
        out.resize(static_cast<std::size_t>(decoded_len));
        return out;
    }

    // Signs message with Polymarket US secret key (Base64 Ed25519 seed/keypair or PEM)
    static std::string sign_polymarket_us(const std::string& secret_key,
                                          const std::string& message) {
        EVP_PKEY* pkey = nullptr;
        if (secret_key.find("-----BEGIN ") != std::string::npos) {
            BIO* bio = BIO_new_mem_buf(secret_key.data(), static_cast<int>(secret_key.size()));
            pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
            BIO_free(bio);
        } else {
            auto raw = base64_decode(secret_key);
            if (raw.size() >= 32) {
                pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, raw.data(), 32);
            }
        }
        if (!pkey) return "";

        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        std::string sig_b64;
        if (ctx && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, pkey) == 1) {
            std::size_t sig_len = 0;
            if (EVP_DigestSign(ctx, nullptr, &sig_len,
                               reinterpret_cast<const unsigned char*>(message.data()),
                               message.size()) == 1) {
                std::vector<unsigned char> sig(sig_len);
                if (EVP_DigestSign(ctx, sig.data(), &sig_len,
                                   reinterpret_cast<const unsigned char*>(message.data()),
                                   message.size()) == 1) {
                    sig_b64 = base64_encode(sig.data(), sig_len);
                }
            }
        }
        if (ctx) EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(pkey);
        return sig_b64;
    }

    // Signs message with Kalshi PEM key (automatically handles both Ed25519 and RSA-PSS SHA-256)
    static std::string sign_kalshi_pem(const std::string& pem_str,
                                       const std::string& message) {
        BIO* bio = BIO_new_mem_buf(pem_str.data(), static_cast<int>(pem_str.size()));
        EVP_PKEY* pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (!pkey) return "";

        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        std::string sig_b64;
        if (ctx) {
            const int key_type = EVP_PKEY_base_id(pkey);
            bool ok = false;
            if (key_type == EVP_PKEY_ED25519) {
                ok = (EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, pkey) == 1);
            } else {
                EVP_PKEY_CTX* pctx = nullptr;
                if (EVP_DigestSignInit(ctx, &pctx, EVP_sha256(), nullptr, pkey) == 1 && pctx) {
                    EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING);
                    EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST);
                    ok = true;
                }
            }

            if (ok) {
                std::size_t sig_len = 0;
                if (EVP_DigestSign(ctx, nullptr, &sig_len,
                                   reinterpret_cast<const unsigned char*>(message.data()),
                                   message.size()) == 1) {
                    std::vector<unsigned char> sig(sig_len);
                    if (EVP_DigestSign(ctx, sig.data(), &sig_len,
                                       reinterpret_cast<const unsigned char*>(message.data()),
                                       message.size()) == 1) {
                        sig_b64 = base64_encode(sig.data(), sig_len);
                    }
                }
            }
        }
        if (ctx) EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(pkey);
        return sig_b64;
    }
};

// ---------------------------------------------------------------------------
// Microsecond Latency Telemetry
// ---------------------------------------------------------------------------
class LatencyTracker {
public:
    void record_us(double us) {
        std::lock_guard<std::mutex> lk(mu_);
        samples_us_.push_back(us);
    }

    struct Summary {
        std::size_t count = 0;
        double min_us = 0.0;
        double p50_us = 0.0;
        double p95_us = 0.0;
        double p99_us = 0.0;
        double max_us = 0.0;
    };

    Summary summarize() const {
        std::lock_guard<std::mutex> lk(mu_);
        Summary s;
        if (samples_us_.empty()) return s;
        std::vector<double> sorted = samples_us_;
        std::sort(sorted.begin(), sorted.end());
        s.count = sorted.size();
        s.min_us = sorted.front();
        s.max_us = sorted.back();
        s.p50_us = sorted[(sorted.size() - 1) * 50 / 100];
        s.p95_us = sorted[(sorted.size() - 1) * 95 / 100];
        s.p99_us = sorted[(sorted.size() - 1) * 99 / 100];
        return s;
    }

private:
    mutable std::mutex mu_;
    std::vector<double> samples_us_;
};

// ---------------------------------------------------------------------------
// O(log L) Incremental L2 Orderbook (integer 0.01-cent / bps price keys)
// ---------------------------------------------------------------------------
struct IncrementalOrderBook {
    MarketBook meta;
    // Price key = round(price * 10000), e.g., $0.5450 -> 5450
    std::map<int, double, std::greater<int>> bids_bps;
    std::map<int, double> offers_bps;
    std::int64_t last_seq = -1;

    static int to_bps(double px) {
        return static_cast<int>(std::llround(px * 10000.0));
    }

    static double from_bps(int bps) {
        return static_cast<double>(bps) / 10000.0;
    }

    void apply_polymarket_snapshot(const JsonValue& md) {
        bids_bps.clear();
        offers_bps.clear();
        meta.state = md.get_string("state", "MARKET_STATE_OPEN");
        meta.transact_time = md.get_string("transactTime", "");

        if (const JsonValue* bids_arr = md.get("bids"); bids_arr && bids_arr->is_array()) {
            for (const auto& entry : bids_arr->arr_val) {
                auto px = entry.get_amount_value("px");
                double qty = entry.get_number_or_string_double("qty", 0.0);
                if (px && *px > 0.0 && *px < 1.0 && qty > 0.0) {
                    bids_bps[to_bps(*px)] = qty;
                }
            }
        }
        if (const JsonValue* offers_arr = md.get("offers"); offers_arr && offers_arr->is_array()) {
            for (const auto& entry : offers_arr->arr_val) {
                auto px = entry.get_amount_value("px");
                double qty = entry.get_number_or_string_double("qty", 0.0);
                if (px && *px > 0.0 && *px < 1.0 && qty > 0.0) {
                    offers_bps[to_bps(*px)] = qty;
                }
            }
        }
    }

    void apply_kalshi_snapshot(const JsonValue& msg, std::int64_t seq = -1) {
        bids_bps.clear();
        offers_bps.clear();
        if (seq >= 0) last_seq = seq;

        auto parse_arr = [this](const JsonValue* arr, bool is_cents, bool is_no_side) {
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
                if (is_no_side) {
                    offers_bps[to_bps(1.0 - px)] = qty;
                } else {
                    bids_bps[to_bps(px)] = qty;
                }
            }
        };

        if (const auto* yf = msg.get("yes_dollars_fp")) parse_arr(yf, false, false);
        else if (const auto* yd = msg.get("yes_dollars")) parse_arr(yd, false, false);
        else if (const auto* yc = msg.get("yes")) parse_arr(yc, true, false);

        if (const auto* nf = msg.get("no_dollars_fp")) parse_arr(nf, false, true);
        else if (const auto* nd = msg.get("no_dollars")) parse_arr(nd, false, true);
        else if (const auto* nc = msg.get("no")) parse_arr(nc, true, true);
    }

    bool apply_kalshi_delta(const JsonValue& msg, std::int64_t seq = -1) {
        if (seq >= 0) {
            if (last_seq >= 0 && seq <= last_seq) return true; // duplicate
            last_seq = seq;
        }
        const std::string side = msg.get_string("side", "");
        double px = msg.get_number_or_string_double("price_dollars", -1.0);
        if (px < 0.0 && msg.get("price")) {
            px = msg.get_number_or_string_double("price", 0.0) / 100.0;
        }
        double delta = msg.get_number_or_string_double("delta_fp", 0.0);
        if (delta == 0.0 && msg.get("delta")) {
            delta = msg.get_number_or_string_double("delta", 0.0);
        }
        if (px <= 0.0 || px >= 1.0 || delta == 0.0) return false;

        if (side == "yes") {
            const int key = to_bps(px);
            const double new_qty = bids_bps[key] + delta;
            if (new_qty <= 1e-6) bids_bps.erase(key);
            else bids_bps[key] = new_qty;
            return true;
        } else if (side == "no") {
            const int key = to_bps(1.0 - px);
            const double new_qty = offers_bps[key] + delta;
            if (new_qty <= 1e-6) offers_bps.erase(key);
            else offers_bps[key] = new_qty;
            return true;
        }
        return false;
    }

    MarketBook to_market_book() const {
        MarketBook b = meta;
        b.bids.clear();
        b.offers.clear();
        b.bids.reserve(bids_bps.size());
        b.offers.reserve(offers_bps.size());
        for (const auto& [bps, qty] : bids_bps) {
            if (qty > 0.0) b.bids.push_back(PriceLevel{from_bps(bps), qty});
        }
        for (const auto& [bps, qty] : offers_bps) {
            if (qty > 0.0) b.offers.push_back(PriceLevel{from_bps(bps), qty});
        }
        return b;
    }
};

// ---------------------------------------------------------------------------
// RFC 6455 TLS WebSocket Client (pure OpenSSL + POSIX sockets)
// ---------------------------------------------------------------------------
class TlsWebSocketClient {
public:
    TlsWebSocketClient() = default;
    ~TlsWebSocketClient() { close_conn(); }

    static std::vector<std::uint8_t> encode_frame(std::uint8_t opcode,
                                                  const std::string& payload,
                                                  bool mask_payload = true) {
        std::vector<std::uint8_t> frame;
        frame.reserve(payload.size() + 14);
        frame.push_back(static_cast<std::uint8_t>(0x80 | (opcode & 0x0F)));

        const std::size_t len = payload.size();
        const std::uint8_t mask_bit = mask_payload ? 0x80 : 0x00;
        if (len <= 125) {
            frame.push_back(static_cast<std::uint8_t>(mask_bit | len));
        } else if (len <= 65535) {
            frame.push_back(static_cast<std::uint8_t>(mask_bit | 126));
            frame.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
            frame.push_back(static_cast<std::uint8_t>(len & 0xFF));
        } else {
            frame.push_back(static_cast<std::uint8_t>(mask_bit | 127));
            for (int shift = 56; shift >= 0; shift -= 8) {
                frame.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(len) >> shift) & 0xFF));
            }
        }

        if (mask_payload) {
            unsigned char mask_key[4] = {0x12, 0x34, 0x56, 0x78};
            RAND_bytes(mask_key, 4);
            frame.insert(frame.end(), mask_key, mask_key + 4);
            for (std::size_t i = 0; i < len; ++i) {
                frame.push_back(static_cast<std::uint8_t>(payload[i]) ^ mask_key[i % 4]);
            }
        } else {
            frame.insert(frame.end(), payload.begin(), payload.end());
        }
        return frame;
    }

    bool connect_wss(const std::string& host,
                     const std::string& port,
                     const std::string& path,
                     const std::vector<std::pair<std::string, std::string>>& extra_headers,
                     std::string& err_out) {
        close_conn();

        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
            err_out = "DNS resolution failed for " + host;
            return false;
        }

        for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
            sock_fd_ = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (sock_fd_ < 0) continue;
            struct timeval tv{5, 0};
            setsockopt(sock_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(sock_fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            if (::connect(sock_fd_, p->ai_addr, p->ai_addrlen) == 0) break;
            ::close(sock_fd_);
            sock_fd_ = -1;
        }
        freeaddrinfo(res);

        if (sock_fd_ < 0) {
            err_out = "TCP connect failed for " + host;
            return false;
        }

        ctx_ = SSL_CTX_new(TLS_client_method());
        if (!ctx_) {
            err_out = "SSL_CTX_new failed";
            close_conn();
            return false;
        }
        SSL_CTX_set_default_verify_paths(ctx_);

        ssl_ = SSL_new(ctx_);
        SSL_set_tlsext_host_name(ssl_, host.c_str());
        SSL_set_fd(ssl_, sock_fd_);
        if (SSL_connect(ssl_) != 1) {
            err_out = "TLS handshake failed for " + host;
            close_conn();
            return false;
        }

        unsigned char nonce[16];
        RAND_bytes(nonce, 16);
        const std::string ws_key = CryptoSigner::base64_encode(nonce, 16);

        std::ostringstream req;
        req << "GET " << path << " HTTP/1.1\r\n"
            << "Host: " << host << "\r\n"
            << "Upgrade: websocket\r\n"
            << "Connection: Upgrade\r\n"
            << "Sec-WebSocket-Key: " << ws_key << "\r\n"
            << "Sec-WebSocket-Version: 13\r\n";
        for (const auto& [hk, hv] : extra_headers) {
            req << hk << ": " << hv << "\r\n";
        }
        req << "\r\n";

        const std::string req_str = req.str();
        if (!ssl_write_all(reinterpret_cast<const std::uint8_t*>(req_str.data()), req_str.size())) {
            err_out = "Failed to send WebSocket upgrade request";
            close_conn();
            return false;
        }

        std::string resp;
        char buf[1024];
        while (resp.find("\r\n\r\n") == std::string::npos) {
            const int n = SSL_read(ssl_, buf, sizeof(buf));
            if (n <= 0) {
                err_out = "WebSocket handshake EOF/timeout for " + host;
                close_conn();
                return false;
            }
            resp.append(buf, static_cast<std::size_t>(n));
            if (resp.size() > 16384) break;
        }

        const auto hdr_end = resp.find("\r\n\r\n");
        if (hdr_end == std::string::npos || resp.find("101") == std::string::npos) {
            const auto nl = resp.find("\r\n");
            err_out = "WebSocket upgrade rejected (" + (nl != std::string::npos ? resp.substr(0, nl) : resp) + ")";
            close_conn();
            return false;
        }

        if (hdr_end + 4 < resp.size()) {
            rx_buf_.insert(rx_buf_.end(), resp.begin() + static_cast<std::ptrdiff_t>(hdr_end + 4), resp.end());
        }
        return true;
    }

    bool send_text(const std::string& text) {
        auto frame = encode_frame(0x01, text, true);
        return ssl_write_all(frame.data(), frame.size());
    }

    bool send_pong(const std::string& payload) {
        auto frame = encode_frame(0x0A, payload, true);
        return ssl_write_all(frame.data(), frame.size());
    }

    // Reads one complete WebSocket message (handles fragmented frames & Ping->Pong).
    // Returns false on fatal disconnect/error; returns true with empty `out_msg` on read timeout.
    bool recv_message(std::string& out_msg) {
        out_msg.clear();
        std::string assembled;
        while (true) {
            std::uint8_t opcode = 0;
            bool fin = false;
            std::string payload;
            const int rc = read_one_frame(fin, opcode, payload);
            if (rc == 0) return true;  // timeout, no message yet
            if (rc < 0) return false;  // disconnected

            if (opcode == 0x08) { // Close
                return false;
            } else if (opcode == 0x09) { // Ping -> Pong
                send_pong(payload);
                continue;
            } else if (opcode == 0x0A) { // Pong
                continue;
            }

            assembled += payload;
            if (fin) {
                out_msg = std::move(assembled);
                return true;
            }
        }
    }

    void close_conn() {
        if (ssl_) {
            SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (ctx_) {
            SSL_CTX_free(ctx_);
            ctx_ = nullptr;
        }
        if (sock_fd_ >= 0) {
            ::close(sock_fd_);
            sock_fd_ = -1;
        }
        rx_buf_.clear();
    }

private:
    int sock_fd_ = -1;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    std::vector<std::uint8_t> rx_buf_;

    bool ssl_write_all(const std::uint8_t* data, std::size_t len) {
        std::size_t sent = 0;
        while (sent < len) {
            const int n = SSL_write(ssl_, data + sent, static_cast<int>(len - sent));
            if (n <= 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    // Ensures at least `need` bytes are in `rx_buf_`. Returns 1=ok, 0=timeout, -1=eof/err.
    int ensure_bytes(std::size_t need) {
        while (rx_buf_.size() < need) {
            std::uint8_t tmp[8192];
            const int n = SSL_read(ssl_, tmp, sizeof(tmp));
            if (n > 0) {
                rx_buf_.insert(rx_buf_.end(), tmp, tmp + n);
            } else {
                const int err = SSL_get_error(ssl_, n);
                if (err == SSL_ERROR_WANT_READ ||
                    (err == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                    return 0;
                }
                return -1;
            }
        }
        return 1;
    }

    int read_one_frame(bool& fin, std::uint8_t& opcode, std::string& payload) {
        const int h_rc = ensure_bytes(2);
        if (h_rc <= 0) return h_rc;

        const std::uint8_t b0 = rx_buf_[0];
        const std::uint8_t b1 = rx_buf_[1];
        fin = (b0 & 0x80) != 0;
        opcode = b0 & 0x0F;
        const bool masked = (b1 & 0x80) != 0;
        std::uint64_t len = b1 & 0x7F;
        std::size_t hdr_len = 2;

        if (len == 126) {
            if (ensure_bytes(hdr_len + 2) <= 0) return -1;
            len = (static_cast<std::uint64_t>(rx_buf_[2]) << 8) | rx_buf_[3];
            hdr_len += 2;
        } else if (len == 127) {
            if (ensure_bytes(hdr_len + 8) <= 0) return -1;
            len = 0;
            for (int k = 0; k < 8; ++k) {
                len = (len << 8) | rx_buf_[2 + k];
            }
            hdr_len += 8;
        }

        std::uint8_t mask_key[4] = {0, 0, 0, 0};
        if (masked) {
            if (ensure_bytes(hdr_len + 4) <= 0) return -1;
            std::memcpy(mask_key, &rx_buf_[hdr_len], 4);
            hdr_len += 4;
        }

        if (ensure_bytes(hdr_len + static_cast<std::size_t>(len)) <= 0) return -1;

        payload.assign(reinterpret_cast<const char*>(&rx_buf_[hdr_len]),
                       static_cast<std::size_t>(len));
        if (masked) {
            for (std::size_t i = 0; i < payload.size(); ++i) {
                payload[i] ^= static_cast<char>(mask_key[i % 4]);
            }
        }
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + static_cast<std::ptrdiff_t>(hdr_len + len));
        return 1;
    }
};

// ---------------------------------------------------------------------------
// Dual-Venue Event-Driven WebSocket Engine (Polymarket US + Kalshi)
// ---------------------------------------------------------------------------
class DualWsArbitrageEngine {
public:
    DualWsArbitrageEngine(const ApiCredentials& creds,
                          const PolymarketUSArbScanner& scanner,
                          PaperBatchExecutor& paper_exec,
                          double /*max_days*/,
                          bool cross_venue)
        : creds_(creds),
          scanner_(scanner),
          paper_exec_(paper_exec),
          cross_venue_(cross_venue) {}

    void register_poly_markets(const std::vector<MarketBook>& metas) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& m : metas) {
            IncrementalOrderBook ob;
            ob.meta = m;
            poly_books_[m.market_slug] = std::move(ob);
        }
    }

    void register_kalshi_markets(const std::vector<MarketBook>& metas) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& m : metas) {
            IncrementalOrderBook ob;
            ob.meta = m;
            kalshi_books_[m.market_slug] = std::move(ob);
        }
    }

    // Processes one raw Polymarket US WS JSON message and returns any triggered cross/single-venue arbs
    std::vector<ArbOpportunity> on_poly_ws_message(const std::string& raw_json) {
        const auto t_recv = std::chrono::steady_clock::now();
        const JsonValue root = MiniJsonParser::parse(raw_json);
        const JsonValue* md = root.get("marketData");
        if (!md || !md->is_object()) return {};

        const std::string slug = md->get_string("marketSlug", "");
        if (slug.empty()) return {};

        std::vector<ArbOpportunity> opps;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            auto it = poly_books_.find(slug);
            if (it == poly_books_.end()) return {};
            it->second.apply_polymarket_snapshot(*md);
            ++poly_updates_;
            opps = evaluate_affected_locked(it->second.meta);
        }

        const double us = std::chrono::duration<double, std::micro>(
                              std::chrono::steady_clock::now() - t_recv)
                              .count();
        latency_.record_us(us);
        return opps;
    }

    // Processes one raw Kalshi WS JSON message (`orderbook_snapshot` or `orderbook_delta`)
    std::vector<ArbOpportunity> on_kalshi_ws_message(const std::string& raw_json) {
        const auto t_recv = std::chrono::steady_clock::now();
        const JsonValue root = MiniJsonParser::parse(raw_json);
        const std::string type = root.get_string("type", "");
        const JsonValue* msg = root.get("msg");
        if (!msg || !msg->is_object()) return {};

        const std::string ticker = msg->get_string("market_ticker", "");
        if (ticker.empty()) return {};
        const std::int64_t seq = static_cast<std::int64_t>(root.get_number_or_string_double("seq", -1.0));

        std::vector<ArbOpportunity> opps;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            auto it = kalshi_books_.find(ticker);
            if (it == kalshi_books_.end()) return {};
            if (type == "orderbook_snapshot") {
                it->second.apply_kalshi_snapshot(*msg, seq);
            } else if (type == "orderbook_delta") {
                it->second.apply_kalshi_delta(*msg, seq);
            } else {
                return {};
            }
            ++kalshi_updates_;
            opps = evaluate_affected_locked(it->second.meta);
        }

        const double us = std::chrono::duration<double, std::micro>(
                              std::chrono::steady_clock::now() - t_recv)
                              .count();
        latency_.record_us(us);
        return opps;
    }

    void run_streaming(double hours,
                       const std::string& log_path,
                       std::function<void(int, const ArbOpportunity&, const PaperBatchReport&)> on_exec_cb) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(static_cast<std::int64_t>(hours * 3600.0));
        std::atomic<bool> stop_flag{false};

        std::vector<std::string> poly_slugs;
        std::vector<std::string> kalshi_tickers;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            for (const auto& [s, _] : poly_books_) poly_slugs.push_back(s);
            for (const auto& [k, _] : kalshi_books_) kalshi_tickers.push_back(k);
        }

        auto poly_worker = [&]() {
            if (!creds_.has_poly() || poly_slugs.empty()) {
                std::cout << "  [PolyUS WS] Skipped (missing KEY_ID_POLY/SECRET_KEY_POLY or 0 slugs).\n";
                return;
            }
            TlsWebSocketClient ws;
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();
            const std::string ts = std::to_string(now_ms);
            const std::string sig = CryptoSigner::sign_polymarket_us(creds_.poly_secret_key, ts + "GET/v1/ws/markets");
            std::string err;
            if (!ws.connect_wss("api.polymarket.us", "443", "/v1/ws/markets",
                                {{"X-PM-Access-Key", creds_.poly_key_id},
                                 {"X-PM-Timestamp", ts},
                                 {"X-PM-Signature", sig}},
                                err)) {
                std::cout << "  [PolyUS WS] Connection failed: " << err << "\n";
                return;
            }
            std::cout << "  [PolyUS WS] Connected to wss://api.polymarket.us/v1/ws/markets ("
                      << poly_slugs.size() << " slugs).\n";

            // Polymarket US allows max 100 markets per subscribe request
            for (std::size_t i = 0; i < poly_slugs.size(); i += 100) {
                const std::size_t end_i = std::min(poly_slugs.size(), i + 100);
                std::ostringstream sub;
                sub << "{\"subscribe\":{\"requestId\":\"md-" << (i / 100)
                    << "\",\"subscriptionType\":\"SUBSCRIPTION_TYPE_MARKET_DATA\",\"marketSlugs\":[";
                for (std::size_t j = i; j < end_i; ++j) {
                    if (j > i) sub << ",";
                    sub << "\"" << poly_slugs[j] << "\"";
                }
                sub << "]}}";
                ws.send_text(sub.str());
            }

            while (!stop_flag.load() && std::chrono::steady_clock::now() < deadline) {
                std::string msg;
                if (!ws.recv_message(msg)) break;
                if (msg.empty()) continue;
                auto opps = on_poly_ws_message(msg);
                handle_live_opps(opps, on_exec_cb);
            }
        };

        auto kalshi_worker = [&]() {
            if (!cross_venue_ || !creds_.has_kalshi() || kalshi_tickers.empty()) {
                if (cross_venue_) {
                    std::cout << "  [Kalshi WS] Skipped (missing KEY_ID_KALSHI/PRIVATE_KEY or 0 matched tickers).\n";
                }
                return;
            }
            TlsWebSocketClient ws;
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();
            const std::string ts = std::to_string(now_ms);
            const std::string sig = CryptoSigner::sign_kalshi_pem(creds_.kalshi_private_pem, ts + "GET/trade-api/ws/v2");
            std::string err;
            if (!ws.connect_wss("api.elections.kalshi.com", "443", "/trade-api/ws/v2",
                                {{"KALSHI-ACCESS-KEY", creds_.kalshi_key_id},
                                 {"KALSHI-ACCESS-TIMESTAMP", ts},
                                 {"KALSHI-ACCESS-SIGNATURE", sig}},
                                err)) {
                std::cout << "  [Kalshi WS] Connection failed: " << err << "\n";
                return;
            }
            std::cout << "  [Kalshi WS] Connected to wss://api.elections.kalshi.com/trade-api/ws/v2 ("
                      << kalshi_tickers.size() << " tickers).\n";

            std::ostringstream sub;
            sub << "{\"id\":1,\"cmd\":\"subscribe\",\"params\":{\"channels\":[\"orderbook_delta\"],\"market_tickers\":[";
            for (std::size_t j = 0; j < kalshi_tickers.size(); ++j) {
                if (j > 0) sub << ",";
                sub << "\"" << kalshi_tickers[j] << "\"";
            }
            sub << "]}}";
            ws.send_text(sub.str());

            while (!stop_flag.load() && std::chrono::steady_clock::now() < deadline) {
                std::string msg;
                if (!ws.recv_message(msg)) break;
                if (msg.empty()) continue;
                auto opps = on_kalshi_ws_message(msg);
                handle_live_opps(opps, on_exec_cb);
            }
        };

        std::thread t_poly(poly_worker);
        std::thread t_kalshi(kalshi_worker);

        while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            const auto lsum = latency_.summarize();
            std::ostringstream stat;
            stat << "[WS Telemetry] PolyUpdates=" << poly_updates_.load()
                 << " | KalshiUpdates=" << kalshi_updates_.load()
                 << " | Signals=" << total_signals_.load()
                 << " | Tick-to-Signal: p50=" << std::fixed << std::setprecision(1) << lsum.p50_us
                 << "us, p99=" << lsum.p99_us << "us (n=" << lsum.count << ")\n";
            std::cout << stat.str();
            if (!log_path.empty()) {
                std::ofstream lout(log_path, std::ios::out | std::ios::app);
                if (lout.is_open()) lout << stat.str();
            }
        }
        stop_flag.store(true);
        if (t_poly.joinable()) t_poly.join();
        if (t_kalshi.joinable()) t_kalshi.join();
    }

    LatencyTracker::Summary latency_summary() const { return latency_.summarize(); }
    std::size_t poly_update_count() const { return poly_updates_.load(); }
    std::size_t kalshi_update_count() const { return kalshi_updates_.load(); }

private:
    ApiCredentials creds_;
    const PolymarketUSArbScanner& scanner_;
    PaperBatchExecutor& paper_exec_;
    bool cross_venue_;

    std::mutex state_mu_;
    std::mutex exec_mu_;
    std::map<std::string, IncrementalOrderBook> poly_books_;
    std::map<std::string, IncrementalOrderBook> kalshi_books_;
    LatencyTracker latency_;
    std::atomic<std::size_t> poly_updates_{0};
    std::atomic<std::size_t> kalshi_updates_{0};
    std::atomic<std::size_t> total_signals_{0};

    std::vector<ArbOpportunity> evaluate_affected_locked(const MarketBook& trigger_meta) {
        std::vector<ArbOpportunity> out;

        // 1. Check Cross-Venue Canonical Match
        const std::string ckey = trigger_meta.canonical_key.to_string();
        if (cross_venue_ && !ckey.empty()) {
            std::vector<MarketBook> p_match, k_match;
            for (const auto& [_, ob] : poly_books_) {
                if (ob.meta.canonical_key.to_string() == ckey) {
                    p_match.push_back(paper_exec_.apply_shadow_depletion(ob.to_market_book()));
                }
            }
            for (const auto& [_, ob] : kalshi_books_) {
                if (ob.meta.canonical_key.to_string() == ckey) {
                    k_match.push_back(paper_exec_.apply_shadow_depletion(ob.to_market_book()));
                }
            }
            if (!p_match.empty() && !k_match.empty()) {
                auto cv = scanner_.scan_cross_venue_books(p_match, k_match);
                out.insert(out.end(), cv.begin(), cv.end());
            }
        }

        // 2. Check Sports Directional Ladder Group
        if (!trigger_meta.sports_ladder.ladder_group_key.empty()) {
            std::vector<MarketBook> l_books;
            for (const auto& [_, ob] : poly_books_) {
                if (ob.meta.sports_ladder.ladder_group_key == trigger_meta.sports_ladder.ladder_group_key) {
                    l_books.push_back(paper_exec_.apply_shadow_depletion(ob.to_market_book()));
                }
            }
            if (l_books.size() >= 2) {
                auto sp = scanner_.scan_sports_directional_ladders(l_books);
                out.insert(out.end(), sp.begin(), sp.end());
            }
        }

        // 3. Check Multi-Outcome Exclusive Event Group
        if (trigger_meta.group_structure == ProductGroupStructure::ExclusiveGroup &&
            !trigger_meta.event_slug.empty()) {
            std::vector<MarketBook> e_books;
            for (const auto& [_, ob] : poly_books_) {
                if (ob.meta.event_slug == trigger_meta.event_slug) {
                    e_books.push_back(paper_exec_.apply_shadow_depletion(ob.to_market_book()));
                }
            }
            if (e_books.size() >= 2) {
                auto ev = scanner_.scan_multi_outcome_event(trigger_meta.event_slug, e_books);
                out.insert(out.end(), ev.begin(), ev.end());
            }
        }

        return out;
    }

    void handle_live_opps(const std::vector<ArbOpportunity>& opps,
                          const std::function<void(int, const ArbOpportunity&, const PaperBatchReport&)>& cb) {
        if (opps.empty()) return;
        std::lock_guard<std::mutex> lk(exec_mu_);
        for (const auto& opp : opps) {
            const int tick_id = static_cast<int>(total_signals_.fetch_add(1) + 1);
            std::map<std::string, MarketBook> snapshot_books;
            {
                std::lock_guard<std::mutex> slk(state_mu_);
                for (const auto& leg : opp.legs) {
                    if (auto it = poly_books_.find(leg.market_slug); it != poly_books_.end()) {
                        snapshot_books[leg.market_slug] = it->second.to_market_book();
                    } else if (auto kit = kalshi_books_.find(leg.market_slug); kit != kalshi_books_.end()) {
                        snapshot_books[leg.market_slug] = kit->second.to_market_book();
                    }
                }
            }
            if (auto rep = paper_exec_.execute_batch_after_latency(opp, snapshot_books)) {
                cb(tick_id, opp, *rep);
            }
        }
    }
};

} // namespace poly_us