// com_tls_material_test — com's three gRPC servers come up when the key is not usable for a moment
// at their start (impl/com_tls.hpp, file mode).
//
// At a system's start com's three servers (:7700, :7710 trace, :7711 log) start on three threads at
// once and each takes its credentials from make_server_creds. A key file that is empty or half
// written at that moment used to fail the servers that read it then ("Invalid private key" in
// BuildAndStart); the trace and log servers did not retry and stayed down. Here three servers start
// the way :7710 and :7711 always did, one BuildAndStart each, while the key is
//   1. half written (a deployed rig: THEIA_COM_TLS_REQUIRED=1), or
//   2. empty (a developer run, where an unusable key used to mean a plaintext server),
// and is written whole a moment later. All three must come up and serve mutual TLS.
// 3. A key that never becomes usable: make_server_creds gives up within its bound.
//
// Throwaway CA, server and client certificates are generated here. No stack, loopback only.
// Exit 0 = pass.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/support/byte_buffer.h>

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "impl/com_tls.hpp"
#include "supervisor_bridge.grpc.pb.h"

namespace sc = services_com;
using grpc::StatusCode;

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); ++failures; } } while (0)

// ── certificates ──────────────────────────────────────────────────────────

struct Cert {
    EVP_PKEY* key = nullptr;
    X509* x = nullptr;
    std::string key_pem, cert_pem;
};

static void add_ext(X509* x, X509* issuer, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer, x, nullptr, nullptr, 0);
    X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, &ctx, nid, const_cast<char*>(value));
    if (!e) { std::fprintf(stderr, "bad extension %d=%s\n", nid, value); std::abort(); }
    X509_add_ext(x, e, -1);
    X509_EXTENSION_free(e);
}

static std::string bio_string(BIO* b) {
    char* d = nullptr;
    long n = BIO_get_mem_data(b, &d);
    std::string s(d, static_cast<size_t>(n));
    BIO_free(b);
    return s;
}

// issuer null = self-signed CA. ou "" = none; san "" = none.
static Cert make_cert(const std::string& cn, const std::string& ou, const std::string& san,
                      const Cert* issuer) {
    static long serial = 1;
    Cert c;
    EVP_PKEY_CTX* kc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    EVP_PKEY_keygen_init(kc);
    EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kc, NID_X9_62_prime256v1);
    EVP_PKEY_keygen(kc, &c.key);
    EVP_PKEY_CTX_free(kc);
    c.x = X509_new();
    X509_set_version(c.x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(c.x), serial++);
    X509_gmtime_adj(X509_getm_notBefore(c.x), -300);
    X509_gmtime_adj(X509_getm_notAfter(c.x), 3600);
    X509_set_pubkey(c.x, c.key);
    X509_NAME* n = X509_get_subject_name(c.x);
    if (!ou.empty())
        X509_NAME_add_entry_by_txt(n, "OU", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(ou.c_str()), -1, -1, 0);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
    X509* iss = issuer ? issuer->x : c.x;
    X509_set_issuer_name(c.x, X509_get_subject_name(iss));
    if (!issuer) {
        add_ext(c.x, c.x, NID_basic_constraints, "critical,CA:TRUE");
        add_ext(c.x, c.x, NID_key_usage, "critical,keyCertSign,cRLSign");
        add_ext(c.x, c.x, NID_subject_key_identifier, "hash");
    } else {
        add_ext(c.x, iss, NID_basic_constraints, "critical,CA:FALSE");
        add_ext(c.x, iss, NID_key_usage, "critical,digitalSignature,keyAgreement");
        add_ext(c.x, iss, NID_ext_key_usage, "clientAuth,serverAuth");
        add_ext(c.x, iss, NID_authority_key_identifier, "keyid:always");
        if (!san.empty()) add_ext(c.x, iss, NID_subject_alt_name, san.c_str());
    }
    X509_sign(c.x, issuer ? issuer->key : c.key, EVP_sha256());
    BIO* kb = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(kb, c.key, nullptr, nullptr, 0, nullptr, nullptr);
    c.key_pem = bio_string(kb);
    BIO* cb = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(cb, c.x);
    c.cert_pem = bio_string(cb);
    return c;
}

static std::string tmp_path(const std::string& name) {
    const char* d = std::getenv("TEST_TMPDIR");
    return std::string(d && *d ? d : "/tmp") + "/com_tls_material_" + name;
}
static void write_file(const std::string& path, const std::string& body) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << body;
}

// ── servers + a call ──────────────────────────────────────────────────────

// Three servers started at once, each as :7710 and :7711 started on origin: one
// make_server_creds, one BuildAndStart, no retry. Returns the bound ports (0 = down).
static std::vector<int> start_three(std::vector<std::unique_ptr<grpc::Server>>& servers) {
    const char* who[] = {"com_grpc_proxy", "trace_forwarder", "log_forwarder"};
    static services::com::TraceStream::Service svc;   // all methods UNIMPLEMENTED
    std::vector<int> ports(3, 0);
    servers.clear();
    servers.resize(3);
    std::vector<std::thread> ts;
    for (int i = 0; i < 3; ++i) {
        ts.emplace_back([&, i] {
            grpc::ServerBuilder b;
            b.AddListeningPort("127.0.0.1:0", sc::make_server_creds(who[i]), &ports[i]);
            b.RegisterService(&svc);
            servers[i] = b.BuildAndStart();
            if (!servers[i]) ports[i] = 0;
        });
    }
    for (auto& t : ts) t.join();
    return ports;
}

// One unary call over mutual TLS. The method is unknown to the server, so a server that
// is up and speaks TLS answers UNIMPLEMENTED (developer run) or PERMISSION_DENIED (the
// role check of a deployed rig); a server that is down or plaintext gives UNAVAILABLE.
static StatusCode call_tls(int port, const std::string& ca, const Cert& who) {
    grpc::SslCredentialsOptions o;
    o.pem_root_certs = ca;
    o.pem_private_key = who.key_pem;
    o.pem_cert_chain = who.cert_pem;
    grpc::ChannelArguments args;
    args.SetSslTargetNameOverride("rig.fleet.theia");
    auto ch = grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port),
                                        grpc::SslCredentials(o), args);
    grpc::GenericStub stub(ch);
    grpc::CompletionQueue cq;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
    grpc::Slice empty("", 0);
    grpc::ByteBuffer req(&empty, 1), resp;
    grpc::Status st;
    auto rpc = stub.PrepareUnaryCall(&ctx, "/services.com.SupervisorView/NoSuchRpc", req, &cq);
    rpc->StartCall();
    rpc->Finish(&resp, &st, reinterpret_cast<void*>(1));
    void* tag = nullptr;
    bool ok = false;
    cq.Next(&tag, &ok);
    cq.Shutdown();
    while (cq.Next(&tag, &ok)) {}
    return st.error_code();
}

// The key at `key_path` starts as `first` and is written whole after `delay_ms`, while the three
// servers start. All three must come up and answer over mutual TLS.
static void case_key_late(const char* name, const std::string& first, int delay_ms,
                          const Cert& ca, const Cert& server, const Cert& client) {
    const std::string crt = tmp_path(std::string(name) + ".crt");
    const std::string key = tmp_path(std::string(name) + ".key");
    write_file(crt, server.cert_pem);
    write_file(key, first);
    ::setenv("THEIA_COM_TLS_CERT", crt.c_str(), 1);
    ::setenv("THEIA_COM_TLS_KEY", key.c_str(), 1);

    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        write_file(key, server.key_pem);
    });
    std::vector<std::unique_ptr<grpc::Server>> servers;
    const std::vector<int> ports = start_three(servers);
    writer.join();

    for (int i = 0; i < 3; ++i) {
        CHECK(ports[i] > 0, "%s: server %d did not start", name, i);
        if (ports[i] <= 0) continue;
        const StatusCode code = call_tls(ports[i], ca.cert_pem, client);
        CHECK(code == StatusCode::UNIMPLEMENTED || code == StatusCode::PERMISSION_DENIED,
              "%s: server %d does not answer over mutual TLS (status %d)", name, i, (int)code);
    }
    for (auto& s : servers) if (s) s->Shutdown();
}

int main() {
    const Cert ca = make_cert("test fleet CA", "", "", nullptr);
    const Cert server = make_cert("rig-a", "rig", "URI:theia:rig:rig-a,DNS:rig.fleet.theia", &ca);
    const Cert client = make_cert("op-a", "operator", "URI:theia:operator:op-a,DNS:op-a", &ca);

    const std::string ca_path = tmp_path("ca.crt");
    write_file(ca_path, ca.cert_pem);
    ::unsetenv("THEIA_COM_TLS_SLOT");
    ::unsetenv("THEIA_COM_INSECURE");
    ::unsetenv("THEIA_COM_DEBUG_RPCS");
    ::setenv("THEIA_COM_TLS_CA", ca_path.c_str(), 1);

    // ── 1. deployed rig, the key half written at the servers' start ───────
    ::setenv("THEIA_COM_TLS_REQUIRED", "1", 1);
    case_key_late("half", server.key_pem.substr(0, server.key_pem.size() / 2), 800,
                  ca, server, client);

    // ── 2. developer run, the key empty at the servers' start ─────────────
    ::unsetenv("THEIA_COM_TLS_REQUIRED");
    case_key_late("empty", "", 800, ca, server, client);

    // ── 3. a key that never becomes usable: bounded, no hang ──────────────
    {
        const std::string crt = tmp_path("never.crt");
        const std::string key = tmp_path("never.key");
        write_file(crt, server.cert_pem);
        write_file(key, "-----BEGIN PRIVATE KEY-----\nnot a key\n");
        ::setenv("THEIA_COM_TLS_CERT", crt.c_str(), 1);
        ::setenv("THEIA_COM_TLS_KEY", key.c_str(), 1);
        const auto t0 = std::chrono::steady_clock::now();
        auto creds = sc::make_server_creds("never");
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(creds != nullptr, "never: no credentials returned");
        CHECK(ms < 15000, "never: make_server_creds took %lld ms", (long long)ms);
    }

    std::fprintf(stderr, "com_tls_material_test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
