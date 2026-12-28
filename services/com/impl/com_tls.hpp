// com_tls — shared gRPC server-credentials builder for com's three gRPC
// servers (ComGrpcProxy :7700, TraceForwarder :7710, LogForwarder :7711).
//
// TLS is OPT-IN: when a server cert path is configured (THEIA_COM_TLS_CERT, or
// the `tls_cert` com param), all com endpoints serve over TLS; otherwise they
// stay insecure (the local-dev default — no flag day). All three ports flip
// together because they share this one helper.
//
// Phase 1 of the crypto/TLS plan (docs/tasks/BACKLOG/grpc-certificates.md):
// file-provided PEMs, key in com's memory. Client cert is OPTIONAL
// (REQUEST_BUT_DONT_VERIFY) — encryption always, mTLS identity when a client
// presents a cert, cert-less clients (rtdb/GUI on a dev box) still connect.
// Phase 3 moves the private key behind the crypto FC so it never lives here.
//
// The three servers also START through here (start_server below): one shared
// bounded retry, and in file mode one read of the PEMs, checked and shared.

#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include <sys/socket.h>
#include <linux/tipc.h>
#include <unistd.h>

#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>

#include <openssl/bio.h>
#include <openssl/engine.h>   // engine-mode TLS key (phase 3)
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <pb_encode.h>
#include <pb_decode.h>

#include "Logger.hh"           // theia::runtime::Logger (the start retries' log lines)
#include "TheiaMsgHeader.hh"   // wire header + kBusTypeRpc / kMsgGenCall
#include "RemoteCodec.hh"      // hash_msg_type_ (service_id)
#include "system/services/crypto/crypto.pb.h"   // CertReq / CertReply / CryptoStatus
#include "impl/com_authz.hpp"   // per-RPC roles (ComAuthzProcessor), attached on a deployed rig

namespace services_com {

// ── crypto cert agreement ────────────────────────────────────────────────
//
// When a TLS SLOT is configured, com does NOT guess about the certificate from
// disk. It ASKS crypto (the authority) via GetCert(slot) over TIPC and acts on
// the answer:
//   - CERT_OK        — crypto returned OK + a PEM → serve TLS with it.
//   - NO_CERT        — crypto says the slot has no cert (UNKNOWN_IDENTIFIER, or
//                      OK with an empty PEM) → the agreed "no certificate
//                      deployed" case → com runs INSECURE.
//   - UNREACHABLE    — crypto didn't answer / errored (connect/recv fail, or a
//                      non-absence CryptoStatus) → com must NOT silently open an
//                      insecure port. The caller fails CLOSED.
// This is the com/crypto certificate agreement: insecure ONLY on crypto's
// explicit "no cert", never on a crypto outage.
enum class CryptoCert { CERT_OK, NO_CERT, UNREACHABLE };

inline CryptoCert crypto_get_cert(const char* who, const std::string& slot,
                                  std::string& pem_out) {
    constexpr uint32_t kCryptoType = 0x80010006u;   // services/crypto CryptoProvider

    int fd = ::socket(AF_TIPC, SOCK_SEQPACKET, 0);
    if (fd < 0) return CryptoCert::UNREACHABLE;
    struct sockaddr_tipc addr{};
    addr.family   = AF_TIPC;
    addr.addrtype = TIPC_SERVICE_ADDR;
    addr.addr.name.name.type     = kCryptoType;
    addr.addr.name.name.instance = 0;
    addr.addr.name.domain = 0;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr, "[%s] gRPC: crypto FC unreachable (connect "
                     "0x%08x) — cannot confirm cert\n", who, kCryptoType);
        ::close(fd);
        return CryptoCert::UNREACHABLE;
    }

    // Encode CertReq{slot}.
    system_services_crypto_CertReq req = system_services_crypto_CertReq_init_zero;
    std::snprintf(req.slot, sizeof(req.slot), "%s", slot.c_str());
    uint8_t reqbuf[256];
    pb_ostream_t os = pb_ostream_from_buffer(reqbuf, sizeof(reqbuf));
    if (!pb_encode(&os, system_services_crypto_CertReq_fields, &req)) {
        ::close(fd); return CryptoCert::UNREACHABLE;
    }
    ::theia::runtime::TheiaMsgHeader hdr{};
    hdr.bus_type           = ::theia::runtime::kBusTypeRpc;
    hdr.msg_type           = ::theia::runtime::kMsgGenCall;
    hdr.proto_len          = static_cast<uint16_t>(os.bytes_written);
    hdr.rpc.service_id     =
        ::theia::runtime::hash_msg_type_("system_services_crypto_CertReq");
    hdr.rpc.method_id      = 0;
    hdr.rpc.correlation_id = 1;
    std::string frame(sizeof(hdr) + os.bytes_written, '\0');
    std::memcpy(frame.data(), &hdr, sizeof(hdr));
    std::memcpy(frame.data() + sizeof(hdr), reqbuf, os.bytes_written);
    if (::send(fd, frame.data(), frame.size(), 0) < 0) {
        ::close(fd); return CryptoCert::UNREACHABLE;
    }

    // Read [TheiaMsgHeader][CertReply nanopb]. CertReply.pem is up to 8 KB.
    std::string rbuf(12 * 1024, '\0');
    ssize_t n = ::recv(fd, rbuf.data(), rbuf.size(), 0);
    ::close(fd);
    if (n < static_cast<ssize_t>(sizeof(::theia::runtime::TheiaMsgHeader)))
        return CryptoCert::UNREACHABLE;
    ::theia::runtime::TheiaMsgHeader rh{};
    std::memcpy(&rh, rbuf.data(), sizeof(rh));
    const uint8_t* body =
        reinterpret_cast<const uint8_t*>(rbuf.data()) + sizeof(rh);
    size_t avail = static_cast<size_t>(n) - sizeof(rh);
    size_t plen  = rh.proto_len <= avail ? rh.proto_len : avail;

    system_services_crypto_CertReply rep =
        system_services_crypto_CertReply_init_zero;
    pb_istream_t is = pb_istream_from_buffer(body, plen);
    if (!pb_decode(&is, system_services_crypto_CertReply_fields, &rep))
        return CryptoCert::UNREACHABLE;

    using CS = system_services_crypto_CryptoStatus;
    // The AGREED "no certificate deployed": crypto explicitly says the slot is
    // unknown, OR answers OK with an empty PEM. Either is an authoritative
    // "there is no cert here" — safe to run insecure.
    if (rep.status == CS::system_services_crypto_CryptoStatus_CryptoStatus_UNKNOWN_IDENTIFIER
        || rep.pem.size == 0) {
        return CryptoCert::NO_CERT;
    }
    if (rep.status == CS::system_services_crypto_CryptoStatus_CryptoStatus_OK) {
        pem_out.assign(reinterpret_cast<const char*>(rep.pem.bytes),
                       rep.pem.size);
        return CryptoCert::CERT_OK;
    }
    // Any other status (BACKEND_ERROR, USAGE_VIOLATION, …) is NOT "no cert" —
    // crypto is present but something is wrong. Do not downgrade silently.
    std::fprintf(stderr, "[%s] gRPC: crypto GetCert(%s) status=%d (%s) — not a "
                 "clean 'no cert'; failing closed\n", who, slot.c_str(),
                 (int)rep.status, rep.message);
    return CryptoCert::UNREACHABLE;
}

// Resolve a TLS material path: prefer the env var, else the com param, else "".
// envvar e.g. "THEIA_COM_TLS_CERT"; param e.g. "tls_cert".
inline std::string tls_path_(const char* envvar, const std::string& param_val) {
    if (const char* e = std::getenv(envvar); e && *e) return e;
    return param_val;
}

inline std::string read_file_(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The one bounded retry of a com server's start, shared by the key load and the
// bind (start_server): 10 attempts 500 ms apart, the retry :7700 has always had.
constexpr int kStartAttempts  = 10;
constexpr int kStartBackoffMs = 500;

// ── file mode: the PEMs read once, checked, shared ───────────────────────
//
// The three servers start on three runnable threads at the same moment. Each
// used to read the certificate and key itself and hand the bytes to gRPC,
// which parses them only in BuildAndStart. A key that did not parse at that
// moment ("Invalid private key": an empty or half-written file, a key that
// is not yet the certificate's, or a provider's key, a PKCS#11 URI, that the
// provider failed to open for one of three threads at once) failed just the
// servers that read it then;
// :7700 retried its bind and came up, :7710 and :7711 had no retry and stayed
// down until the next start.
//
// Now the PEMs are read once per process, under one lock, and checked the way
// gRPC will use them: the key parses, the certificate parses, the key is the
// certificate's, and the CA parses (it must be there on a deployed rig,
// need_ca; elsewhere an absent CA means no pinning). A failed check is tried
// again after kStartBackoffMs, one log line per attempt, up to kStartAttempts.
// The outcome (checked material, or the last failure) is kept and shared by
// all three servers, so they flip together.
struct FileMaterial {
    bool ok = false;
    std::string cert, key, ca;
    std::string why;   // the failure, when !ok
};

// Check PEMs as gRPC's TLS layer will load them. Empty = no file or an empty one.
inline bool check_file_material_(const std::string& cert, const std::string& key,
                                 const std::string& ca, std::string& why) {
    if (cert.empty()) { why = "certificate empty or unreadable"; return false; }
    if (key.empty())  { why = "key empty or unreadable"; return false; }
    bool ok = false;
    BIO* kb = BIO_new_mem_buf(key.data(), static_cast<int>(key.size()));
    BIO* cb = BIO_new_mem_buf(cert.data(), static_cast<int>(cert.size()));
    // No passphrase: the empty one, as gRPC passes it.
    EVP_PKEY* k = kb ? PEM_read_bio_PrivateKey(kb, nullptr, nullptr, const_cast<char*>("")) : nullptr;
    X509* x = cb ? PEM_read_bio_X509(cb, nullptr, nullptr, const_cast<char*>("")) : nullptr;
    if (!k)                                      why = "key does not parse";
    else if (!x)                                 why = "certificate does not parse";
    else if (X509_check_private_key(x, k) != 1)  why = "key is not the certificate's";
    else                                         ok = true;
    X509_free(x);
    EVP_PKEY_free(k);
    BIO_free(cb);
    BIO_free(kb);
    if (ok && !ca.empty()) {
        BIO* ab = BIO_new_mem_buf(ca.data(), static_cast<int>(ca.size()));
        X509* a = ab ? PEM_read_bio_X509(ab, nullptr, nullptr, const_cast<char*>("")) : nullptr;
        if (!a) { why = "CA does not parse"; ok = false; }
        X509_free(a);
        BIO_free(ab);
    }
    ERR_clear_error();   // a failed parse leaves this thread's error queue full
    return ok;
}

inline const FileMaterial& file_material_(const char* who, ::theia::runtime::Logger& log,
                                          const std::string& cert_path,
                                          const std::string& key_path,
                                          const std::string& ca_path,
                                          bool need_ca) {
    static std::mutex mtx;
    static std::map<std::string, FileMaterial> loaded;   // by the three paths
    std::lock_guard<std::mutex> lk(mtx);   // the other servers wait for this one load
    const std::string id = cert_path + '\n' + key_path + '\n' + ca_path + (need_ca ? "\n1" : "\n0");
    if (auto it = loaded.find(id); it != loaded.end()) return it->second;

    FileMaterial m;
    for (int attempt = 1; attempt <= kStartAttempts; ++attempt) {
        m.cert = read_file_(cert_path);
        m.key  = read_file_(key_path);
        m.ca   = ca_path.empty() ? std::string() : read_file_(ca_path);
        if (need_ca && m.ca.empty()) m.why = "CA empty or unreadable";
        else if (check_file_material_(m.cert, m.key, m.ca, m.why)) { m.ok = true; break; }
        if (attempt < kStartAttempts) {
            log.warn(std::string("[") + who + "] gRPC: TLS material not usable (" + m.why +
                     "; cert=" + cert_path + " key=" + key_path + ") — attempt " +
                     std::to_string(attempt) + "/" + std::to_string(kStartAttempts) +
                     ", retrying in " + std::to_string(kStartBackoffMs) + "ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(kStartBackoffMs));
        }
    }
    if (!m.ok) {
        m.cert.clear(); m.key.clear(); m.ca.clear();
        log.error(std::string("[") + who + "] gRPC: TLS material not usable after " +
                  std::to_string(kStartAttempts) + " attempts (" + m.why + "; cert=" +
                  cert_path + " key=" + key_path + ")");
    }
    return loaded.emplace(id, std::move(m)).first->second;
}

// ENGINE MODE (phase 3 — key never enters com). When THEIA_COM_TLS_SLOT is set,
// com hands gRPC's TLS layer the OpenSSL engine key string
// `engine:theia_crypto:<slot>` instead of the private-key bytes. grpc loads it
// via ENGINE_load_private_key (system OpenSSL keeps engine support), and every
// handshake-signing op is proxied by the theia_crypto engine to the crypto FC's
// PrivateKeyOp over TIPC — the private key NEVER LEAVES the FC. The cert is
// public, so it's still read from the slot's .crt directly.
inline bool engine_mode_key(const char* who, const std::string& slot,
                            std::string& key_out, std::string& cert_out) {
    // Load + register the engine ONCE, thread-safely. com runs three gRPC
    // servers on three runnable threads (ComGrpcProxy/TraceForwarder/
    // LogForwarder); they all call make_server_creds near-simultaneously, and
    // OpenSSL's ENGINE_load_dynamic/ENGINE_add global state is NOT thread-safe.
    // std::call_once serializes it so exactly one thread loads the engine and
    // the rest see the result (no concurrent ENGINE-global races, which made
    // some servers spuriously fail "not loadable").
    static std::once_flag once;
    static bool engine_ok = false;
    std::call_once(once, [who]() {
        const char* so = std::getenv("THEIA_CRYPTO_ENGINE");
        std::string path = so && *so ? so : "theia_crypto_engine.so";
        ENGINE_load_dynamic();
        ENGINE* dyn = ENGINE_by_id("dynamic");
        if (!dyn) {
            std::fprintf(stderr, "[%s] gRPC: no OpenSSL dynamic engine loader\n",
                         who);
            return;
        }
        // After LOAD the `dyn` handle BECOMES the theia_crypto engine (the
        // dynamic loader rebinds it in place). ENGINE_add registers it under id
        // "theia_crypto" so grpc's ENGINE_by_id finds it; ENGINE_init activates.
        ENGINE_ctrl_cmd_string(dyn, "SO_PATH", path.c_str(), 0);
        ENGINE_ctrl_cmd_string(dyn, "ID", "theia_crypto", 0);
        if (!ENGINE_ctrl_cmd_string(dyn, "LOAD", nullptr, 0) ||
            !ENGINE_init(dyn)) {
            std::fprintf(stderr, "[%s] gRPC: theia_crypto engine '%s' not "
                         "loadable — cannot use TLS slot\n", who, path.c_str());
            ENGINE_free(dyn);
            return;
        }
        ENGINE_add(dyn);          // register under id "theia_crypto"
        ENGINE_free(dyn);         // ENGINE_add took a ref
        engine_ok = true;
    });
    if (!engine_ok) return false;
    key_out = "engine:theia_crypto:" + slot;
    // The cert is NO LONGER read here — it comes from crypto's GetCert reply
    // (the certificate agreement in make_server_creds). engine_mode_key only
    // sets up the engine + the opaque key string. cert_out is left untouched.
    (void)cert_out;
    return true;
}

// Build the ServerCredentials for a com gRPC server. Modes (in priority):
//   1. THEIA_COM_TLS_SLOT set → ENGINE mode: key never enters com (phase 3).
//   2. THEIA_COM_TLS_CERT set → file mode: PEM cert+key from paths (phase 1).
//   3. neither               → InsecureServerCredentials (dev default).
// Client cert is OPTIONAL in both TLS modes.
//
// `who` is the caller node name, for the one-line log.
// DEPLOYMENT POLICY (hardening C1). A deployed rig's launcher (theia-run.sh) exports
// THEIA_COM_TLS_REQUIRED=1: then com serves MUTUAL TLS or does not start. A missing certificate,
// key or CA, or an empty crypto slot, is fatal (std::abort), never a silent plaintext fallback, and
// client certificates are always required and verified against the CA. Plaintext exists only as an
// explicit debug choice (THEIA_COM_INSECURE=1, see theia-run.sh), which removes REQUIRED and is
// logged on every start. Without either variable (a developer's `theia start`) the old opt-in
// behaviour stays.
inline bool tls_required_() {
    const char* e = std::getenv("THEIA_COM_TLS_REQUIRED");
    return e && *e && std::string(e) != "0";
}
[[noreturn]] inline void tls_fatal_(const char* who, const char* why) {
    std::fprintf(stderr, "[%s] gRPC: THEIA_COM_TLS_REQUIRED=1 and %s — refusing to serve "
                 "(mutual TLS is mandatory on a deployed rig; debug: THEIA_COM_INSECURE=1)\n", who, why);
    std::fflush(stderr);
    std::abort();
}
inline std::shared_ptr<grpc::ServerCredentials> insecure_or_fatal_(const char* who, const char* why) {
    if (tls_required_()) tls_fatal_(who, why);
    return grpc::InsecureServerCredentials();
}
// The TLS credentials of a com server. On a deployed rig they carry the per-RPC role check
// (com_authz.hpp): every call is authorized from the verified client certificate before any
// handler runs. A developer run (no REQUIRED) stays open, as before.
inline std::shared_ptr<grpc::ServerCredentials> ssl_creds_(
        const char* who, const grpc::SslServerCredentialsOptions& opts) {
    auto creds = grpc::SslServerCredentials(opts);
    if (tls_required_()) {
        creds->SetAuthMetadataProcessor(std::make_shared<ComAuthzProcessor>(who));
        std::fprintf(stderr, "[%s] gRPC: per-RPC roles on (operator < gs; a board certificate is no caller; debug RPCs %s)\n",
                     who, debug_rpcs_enabled() ? "ENABLED by THEIA_COM_DEBUG_RPCS=1" : "off");
    }
    return creds;
}

inline std::shared_ptr<grpc::ServerCredentials> make_server_creds(
        const char* who,
        const std::string& cert_param = "",
        const std::string& key_param = "",
        const std::string& ca_param = "",
        ::theia::runtime::Logger* log = nullptr) {   // null = the process logger
    ::theia::runtime::Logger& lg = log ? *log : ::theia::runtime::process_logger();
    const std::string ca_path  = tls_path_("THEIA_COM_TLS_CA",  ca_param);
    const char* slot_env = std::getenv("THEIA_COM_TLS_SLOT");
    const bool engine = slot_env && *slot_env;
    const std::string cert_path = tls_path_("THEIA_COM_TLS_CERT", cert_param);
    const std::string key_path  = tls_path_("THEIA_COM_TLS_KEY", key_param);

    // File mode takes its PEMs, the CA among them, from the one checked load
    // shared by the three servers; the other modes read the CA here.
    const FileMaterial* fm = !engine && !cert_path.empty()
        ? &file_material_(who, lg, cert_path, key_path, ca_path, tls_required_())
        : nullptr;
    if (fm && !fm->ok) {
        std::fprintf(stderr, "[%s] gRPC: TLS requested but cert/key not usable "
                     "(%s; cert=%s key=%s) — falling back to INSECURE\n",
                     who, fm->why.c_str(), cert_path.c_str(), key_path.c_str());
        return insecure_or_fatal_(who, ("TLS material not usable: " + fm->why).c_str());
    }
    const std::string ca_cert  = fm ? fm->ca : read_file_(ca_path);   // "" = no CA pinning
    if (ca_cert.empty() && tls_required_())
        tls_fatal_(who, "no readable CA (THEIA_COM_TLS_CA): client certificates could not be verified");

    // MUTUAL auth when a CA is pinned: a CA means we know who may connect, so
    // REQUIRE + VERIFY the client cert (the GUI/rtdb present one signed by the
    // same dev CA). Without a CA we can't verify anyone — fall back to
    // REQUEST_BUT_DONT_VERIFY (encryption only; cert-less dev clients connect).
    const auto client_auth = ca_cert.empty()
        ? GRPC_SSL_REQUEST_CLIENT_CERTIFICATE_BUT_DONT_VERIFY
        : GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY;
    const char* client_auth_str = ca_cert.empty()
        ? "client-cert optional (no CA pinned)"
        : "MUTUAL — client cert required + verified vs CA";

    // ---- mode 1: engine (key never in com) --------------------------------
    //
    // The com/crypto CERTIFICATE AGREEMENT. com does not read the cert from disk
    // and does not guess: it ASKS crypto via GetCert(slot). Only crypto's
    // explicit "no cert deployed" enables insecure mode; a crypto outage or a
    // non-absence error fails CLOSED (the supervisor restarts com, which retries
    // once crypto is up — never a silent insecure port).
    if (engine) {
        const char* slot = slot_env;
        std::string crypto_cert;
        const CryptoCert agree = crypto_get_cert(who, slot, crypto_cert);

        if (agree == CryptoCert::NO_CERT) {
            std::fprintf(stderr, "[%s] gRPC: crypto reports NO certificate for "
                         "slot '%s' (not deployed) — running INSECURE by "
                         "agreement\n", who, slot);
            return insecure_or_fatal_(who, "no usable server certificate/key");
        }
        if (agree == CryptoCert::UNREACHABLE) {
            // FAIL-CLOSED: we could not get crypto's authoritative answer, so we
            // refuse to serve rather than open an insecure port. The supervisor
            // restarts com; once crypto is reachable the agreement resolves.
            std::fprintf(stderr, "[%s] gRPC: FAIL-CLOSED — crypto did not confirm "
                         "the cert for slot '%s' (unreachable / error). Refusing "
                         "to serve insecurely; aborting for supervisor restart.\n",
                         who, slot);
            std::abort();
        }

        // CERT_OK: crypto returned the cert. Bind the ENGINE private key (so the
        // key never enters com) paired with crypto's cert.
        std::string eng_key, eng_cert_unused;
        if (!engine_mode_key(who, slot, eng_key, eng_cert_unused)) {
            std::fprintf(stderr, "[%s] gRPC: FAIL-CLOSED — crypto has a cert for "
                         "slot '%s' but the theia_crypto engine failed to load; "
                         "refusing to serve. Aborting for restart.\n", who, slot);
            std::abort();
        }
        grpc::SslServerCredentialsOptions ssl_opts(client_auth);
        ssl_opts.pem_root_certs = ca_cert;
        ssl_opts.pem_key_cert_pairs.push_back({eng_key, crypto_cert});
        std::fprintf(stderr, "[%s] gRPC: TLS on (slot '%s', cert from crypto, "
                     "engine key — private key never in com; %s)\n",
                     who, slot, client_auth_str);
        return ssl_creds_(who, ssl_opts);
    }

    // ---- mode 2: file PEM (phase 1) ---------------------------------------
    if (!fm) {
        std::fprintf(stderr, "[%s] gRPC: TLS off (no THEIA_COM_TLS_SLOT / "
                     "THEIA_COM_TLS_CERT) — InsecureServerCredentials\n", who);
        return insecure_or_fatal_(who, "no usable server certificate/key");
    }
    grpc::SslServerCredentialsOptions ssl_opts(client_auth);
    ssl_opts.pem_root_certs = ca_cert;
    ssl_opts.pem_key_cert_pairs.push_back({fm->key, fm->cert});
    std::fprintf(stderr, "[%s] gRPC: TLS on (cert=%s, file key; %s)\n",
                 who, cert_path.c_str(), client_auth_str);
    return ssl_creds_(who, ssl_opts);
}

// ── starting a com server ────────────────────────────────────────────────
//
// All three gRPC servers start through here, each with the bounded retry
// :7700 has always had (kStartAttempts × kStartBackoffMs): on a supervisor
// restart or an OTA swap the previous com may not have released the port yet,
// and a server that gives up at once leaves a live com without that edge until
// the next start. Each attempt takes fresh credentials (in file mode the
// shared, checked material) and builds under one lock, so the three servers
// never hand their PEMs to gRPC's TLS layer at the same moment. A failed
// attempt is one log line through the node's logger. `add` registers the
// server's services on each attempt's builder; `port`, when given, receives
// the bound port (":0" in a test). Null = no server after the last attempt.
inline std::unique_ptr<grpc::Server> start_server(
        const char* who, ::theia::runtime::Logger& log, const std::string& listen,
        const std::function<void(grpc::ServerBuilder&)>& add, int* port = nullptr) {
    static std::mutex build_mtx;
    for (int attempt = 1; attempt <= kStartAttempts; ++attempt) {
        auto creds = make_server_creds(who, "", "", "", &log);
        std::unique_ptr<grpc::Server> server;
        {
            std::lock_guard<std::mutex> lk(build_mtx);
            grpc::ServerBuilder b;
            b.AddListeningPort(listen, creds, port);
            add(b);
            server = b.BuildAndStart();
        }
        if (server) return server;
        if (attempt < kStartAttempts) {
            log.warn(std::string("[") + who + "] gRPC server on " + listen +
                     " did not start (attempt " + std::to_string(attempt) + "/" +
                     std::to_string(kStartAttempts) + ") — retrying in " +
                     std::to_string(kStartBackoffMs) + "ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(kStartBackoffMs));
        }
    }
    log.error(std::string("[") + who + "] gRPC server on " + listen + " did not start after " +
              std::to_string(kStartAttempts) + " attempts");
    return nullptr;
}

}  // namespace services_com
