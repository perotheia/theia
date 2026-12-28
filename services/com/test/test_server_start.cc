// com_server_start_test — the one start of com's three gRPC servers (impl/com_tls.hpp start_server).
//
// 1. A port still held (the previous com not yet gone) and freed a moment later: start_server
//    retries and the server comes up on it.
// 2. A port that stays held: start_server gives up within its bound and returns null.
// 3. The three servers through start_server at once while the key is half written (a deployed
//    rig): all three come up.
//
// Throwaway certificates are generated here. No stack, loopback only. Exit 0 = pass.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "Logger.hh"
#include "impl/com_tls.hpp"
#include "supervisor_bridge.grpc.pb.h"

namespace sc = services_com;

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); ++failures; } } while (0)

// A plain listening socket on 127.0.0.1 (no SO_REUSEPORT, so gRPC cannot share it). Returns the fd.
static int hold_port(int* port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(fd, 1) != 0) {
        std::fprintf(stderr, "cannot hold a loopback port\n");
        std::abort();
    }
    socklen_t n = sizeof(a);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
    *port = ntohs(a.sin_port);
    return fd;
}

static std::string bio_string(BIO* b) {
    char* d = nullptr;
    long n = BIO_get_mem_data(b, &d);
    std::string s(d, static_cast<size_t>(n));
    BIO_free(b);
    return s;
}

// A self-signed certificate and its key, PEM.
static void make_self_signed(std::string& cert_pem, std::string& key_pem) {
    EVP_PKEY* k = nullptr;
    EVP_PKEY_CTX* kc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    EVP_PKEY_keygen_init(kc);
    EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kc, NID_X9_62_prime256v1);
    EVP_PKEY_keygen(kc, &k);
    EVP_PKEY_CTX_free(kc);
    X509* x = X509_new();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -300);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600);
    X509_set_pubkey(x, k);
    X509_NAME_add_entry_by_txt(X509_get_subject_name(x), "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("rig-a"), -1, -1, 0);
    X509_set_issuer_name(x, X509_get_subject_name(x));
    X509_sign(x, k, EVP_sha256());
    BIO* kb = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(kb, k, nullptr, nullptr, 0, nullptr, nullptr);
    key_pem = bio_string(kb);
    BIO* cb = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(cb, x);
    cert_pem = bio_string(cb);
    X509_free(x);
    EVP_PKEY_free(k);
}

static std::string tmp_path(const std::string& name) {
    const char* d = std::getenv("TEST_TMPDIR");
    return std::string(d && *d ? d : "/tmp") + "/com_server_start_" + name;
}
static void write_file(const std::string& path, const std::string& body) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << body;
}

int main() {
    auto log = ::theia::runtime::MakeConsoleLogger();
    services::com::TraceStream::Service svc;   // all methods UNIMPLEMENTED
    auto add = [&](grpc::ServerBuilder& b) { b.RegisterService(&svc); };

    ::unsetenv("THEIA_COM_TLS_SLOT");
    ::unsetenv("THEIA_COM_TLS_REQUIRED");
    ::unsetenv("THEIA_COM_TLS_CERT");
    ::unsetenv("THEIA_COM_TLS_KEY");
    ::unsetenv("THEIA_COM_TLS_CA");

    // ── 1. port held, freed after a moment ────────────────────────────────
    {
        int port = 0;
        const int fd = hold_port(&port);
        std::thread release([fd] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            ::close(fd);
        });
        auto srv = sc::start_server("held_then_freed", *log, "127.0.0.1:" + std::to_string(port), add);
        release.join();
        CHECK(srv != nullptr, "held then freed: no server on port %d", port);
        if (srv) srv->Shutdown();
    }

    // ── 2. port held throughout: bounded, null ────────────────────────────
    {
        int port = 0;
        const int fd = hold_port(&port);
        const auto t0 = std::chrono::steady_clock::now();
        auto srv = sc::start_server("held", *log, "127.0.0.1:" + std::to_string(port), add);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        ::close(fd);
        CHECK(srv == nullptr, "held: a server started on a held port");
        CHECK(ms >= (sc::kStartAttempts - 1) * sc::kStartBackoffMs && ms < 15000,
              "held: gave up after %lld ms", (long long)ms);
        if (srv) srv->Shutdown();
    }

    // ── 3. three servers at once, the key half written at their start ─────
    {
        std::string cert_pem, key_pem;
        make_self_signed(cert_pem, key_pem);
        const std::string ca = tmp_path("ca.crt");
        const std::string crt = tmp_path("server.crt");
        const std::string key = tmp_path("server.key");
        write_file(ca, cert_pem);   // self-signed: its own CA
        write_file(crt, cert_pem);
        write_file(key, key_pem.substr(0, key_pem.size() / 2));
        ::setenv("THEIA_COM_TLS_CA", ca.c_str(), 1);
        ::setenv("THEIA_COM_TLS_CERT", crt.c_str(), 1);
        ::setenv("THEIA_COM_TLS_KEY", key.c_str(), 1);
        ::setenv("THEIA_COM_TLS_REQUIRED", "1", 1);

        std::thread writer([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            write_file(key, key_pem);
        });
        const char* who[] = {"com_grpc_proxy", "trace_forwarder", "log_forwarder"};
        std::vector<std::unique_ptr<grpc::Server>> servers(3);
        std::vector<int> ports(3, 0);
        std::vector<std::thread> ts;
        for (int i = 0; i < 3; ++i)
            ts.emplace_back([&, i] {
                servers[i] = sc::start_server(who[i], *log, "127.0.0.1:0", add, &ports[i]);
            });
        for (auto& t : ts) t.join();
        writer.join();
        for (int i = 0; i < 3; ++i) {
            CHECK(servers[i] != nullptr && ports[i] > 0, "three: %s did not start", who[i]);
            if (servers[i]) servers[i]->Shutdown();
        }
        ::unsetenv("THEIA_COM_TLS_REQUIRED");
    }

    std::fprintf(stderr, "com_server_start_test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
