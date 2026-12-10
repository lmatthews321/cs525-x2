#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum {
    HOST_BUFFER_SIZE = 128,
    SERVICE_BUFFER_SIZE = 32
};

typedef struct {
    char *host;
    char *port;
} target_t;

typedef struct {
    X509 **certs;
    size_t count;
} cert_chain_t;

static void
usage(FILE *stream)
{
    fprintf(stream, "Usage: tlscheck [-4 | -6] [-n trials] host[:port] ...\n");
}

static bool
parse_port(const char *text, char **port_out)
{
    char *end = NULL;
    const char *digit;
    long port;

    if (text == NULL || *text == '\0') {
        return false;
    }
    for (digit = text; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            return false;
        }
    }
    errno = 0;
    port = strtol(text, &end, 10);
    if (errno != 0 || *end != '\0' || port < 1 || port > 65535) {
        return false;
    }
    *port_out = strdup(text);
    return *port_out != NULL;
}

static bool
valid_unbracketed_host(const char *host)
{
    const unsigned char *p;

    if (host == NULL || *host == '\0') {
        return false;
    }
    for (p = (const unsigned char *)host; *p != '\0'; ++p) {
        if (*p <= 0x20 || *p == 0x7f || *p == '/' || *p == '[' || *p == ']') {
            return false;
        }
    }
    return true;
}

static bool
parse_target(const char *arg, target_t *target)
{
    const char *host_start = arg;
    const char *host_end = NULL;
    const char *port_text = NULL;
    char *host = NULL;
    size_t host_len;
    size_t colon_count = 0;
    const char *p;
    struct in6_addr ipv6;

    memset(target, 0, sizeof(*target));
    if (arg == NULL || *arg == '\0') {
        return false;
    }

    if (*arg == '[') {
        const char *close = strchr(arg + 1, ']');
        if (close == NULL || close == arg + 1) {
            return false;
        }
        host_start = arg + 1;
        host_end = close;
        if (inet_pton(AF_INET6, host_start, &ipv6) != 1) {
            return false;
        }
        if (close[1] == ':') {
            port_text = close + 2;
        } else if (close[1] != '\0') {
            return false;
        }
        if (strchr(close + 1, ']') != NULL) {
            return false;
        }
    } else {
        for (p = arg; *p != '\0'; ++p) {
            if (*p == ':') {
                ++colon_count;
                host_end = p;
            }
        }
        if (colon_count == 1) {
            port_text = host_end + 1;
        } else if (colon_count > 1) {
            host_end = NULL;
            if (inet_pton(AF_INET6, arg, &ipv6) != 1) {
                return false;
            }
        }
    }

    if (host_end == NULL) {
        host_len = strlen(host_start);
    } else {
        host_len = (size_t)(host_end - host_start);
    }
    if (host_len == 0) {
        return false;
    }
    host = malloc(host_len + 1);
    if (host == NULL) {
        return false;
    }
    memcpy(host, host_start, host_len);
    host[host_len] = '\0';
    if (*arg != '[' && !valid_unbracketed_host(host)) {
        free(host);
        return false;
    }
    if (*arg == '[' && strchr(host, ']') != NULL) {
        free(host);
        return false;
    }

    target->host = host;
    if (port_text == NULL) {
        target->port = strdup("443");
        if (target->port == NULL) {
            free(target->host);
            target->host = NULL;
            return false;
        }
    } else if (!parse_port(port_text, &target->port)) {
        free(target->host);
        target->host = NULL;
        return false;
    }
    return true;
}

static double
elapsed_ms(const struct timespec *start, const struct timespec *end)
{
    double seconds = (double)(end->tv_sec - start->tv_sec);
    double nanoseconds = (double)(end->tv_nsec - start->tv_nsec);
    return seconds * 1000.0 + nanoseconds / 1000000.0;
}

static int
compare_doubles(const void *left, const void *right)
{
    double a = *(const double *)left;
    double b = *(const double *)right;
    return (a > b) - (a < b);
}

static double
median(double *values, size_t count)
{
    qsort(values, count, sizeof(*values), compare_doubles);
    if (count % 2 == 0) {
        return (values[count / 2 - 1] + values[count / 2]) / 2.0;
    }
    return values[count / 2];
}

static void
free_chain(cert_chain_t *chain)
{
    size_t i;
    for (i = 0; i < chain->count; ++i) {
        X509_free(chain->certs[i]);
    }
    free(chain->certs);
    chain->certs = NULL;
    chain->count = 0;
}

static bool
copy_peer_chain(SSL *ssl, cert_chain_t *chain)
{
    X509 *leaf = SSL_get1_peer_certificate(ssl);
    STACK_OF(X509) *peer_chain = SSL_get_peer_cert_chain(ssl);
    int peer_count = peer_chain == NULL ? 0 : sk_X509_num(peer_chain);
    bool peer_has_leaf = peer_count > 0 && leaf != NULL &&
                         X509_cmp(sk_X509_value(peer_chain, 0), leaf) == 0;
    size_t count = (size_t)peer_count + ((leaf != NULL && !peer_has_leaf) ? 1U : 0U);
    size_t out = 0;
    int i;

    free_chain(chain);
    if (count == 0) {
        X509_free(leaf);
        return true;
    }
    chain->certs = calloc(count, sizeof(*chain->certs));
    if (chain->certs == NULL) {
        X509_free(leaf);
        return false;
    }
    if (leaf != NULL && !peer_has_leaf) {
        chain->certs[out++] = leaf;
        leaf = NULL;
    }
    for (i = 0; i < peer_count; ++i) {
        X509 *cert = sk_X509_value(peer_chain, i);
        if (X509_up_ref(cert) != 1) {
            X509_free(leaf);
            chain->count = out;
            free_chain(chain);
            return false;
        }
        chain->certs[out++] = cert;
    }
    X509_free(leaf);
    chain->count = out;
    return true;
}

static char *
format_name(X509_NAME *name)
{
    BIO *bio = BIO_new(BIO_s_mem());
    char *data = NULL;
    char *result = NULL;
    long length;

    if (bio == NULL) {
        return NULL;
    }
    if (X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253) < 0) {
        BIO_free(bio);
        return NULL;
    }
    length = BIO_get_mem_data(bio, &data);
    if (length >= 0) {
        result = malloc((size_t)length + 1);
        if (result != NULL) {
            memcpy(result, data, (size_t)length);
            result[length] = '\0';
        }
    }
    BIO_free(bio);
    return result;
}

static void
print_dns_names(X509 *leaf)
{
    GENERAL_NAMES *names = X509_get_ext_d2i(leaf, NID_subject_alt_name, NULL, NULL);
    int i;
    bool first = true;

    printf("  Subject Alternative Names (DNS): ");
    if (names != NULL) {
        for (i = 0; i < sk_GENERAL_NAME_num(names); ++i) {
            GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
            if (name->type == GEN_DNS) {
                const unsigned char *value = ASN1_STRING_get0_data(name->d.dNSName);
                int length = ASN1_STRING_length(name->d.dNSName);
                if (!first) {
                    printf(", ");
                }
                printf("%.*s", length, (const char *)value);
                first = false;
            }
        }
        GENERAL_NAMES_free(names);
    }
    if (first) {
        printf("(none)");
    }
    printf("\n");
}

static double
asn1_days_between(const ASN1_TIME *start, const ASN1_TIME *end, bool *ok)
{
    int days = 0;
    int seconds = 0;
    *ok = ASN1_TIME_diff(&days, &seconds, start, end) == 1;
    if (!*ok) {
        return 0.0;
    }
    return (double)days + (double)seconds / 86400.0;
}

static bool
check_dates(const cert_chain_t *chain, char *reason, size_t reason_size)
{
    ASN1_TIME *now = ASN1_TIME_set(NULL, time(NULL));
    size_t i;
    bool result = true;

    if (now == NULL) {
        snprintf(reason, reason_size, "could not read the current time");
        return false;
    }
    for (i = 0; i < chain->count; ++i) {
        bool before_ok;
        bool after_ok;
        double since_start = asn1_days_between(X509_get0_notBefore(chain->certs[i]), now, &before_ok);
        double until_end = asn1_days_between(now, X509_get0_notAfter(chain->certs[i]), &after_ok);
        if (!before_ok || !after_ok) {
            snprintf(reason, reason_size, "certificate %zu has an invalid validity time", i + 1);
            result = false;
            break;
        }
        if (since_start < 0.0 || until_end < 0.0) {
            snprintf(reason, reason_size, "certificate %zu is not valid right now", i + 1);
            result = false;
            break;
        }
    }
    ASN1_TIME_free(now);
    if (chain->count == 0) {
        snprintf(reason, reason_size, "the server sent no certificate");
        return false;
    }
    if (result) {
        snprintf(reason, reason_size, "all server certificates are valid now");
    }
    return result;
}

static bool
dns_equal(const char *left, size_t left_len, const char *right, size_t right_len)
{
    if (left_len > 0 && left[left_len - 1] == '.') {
        --left_len;
    }
    if (right_len > 0 && right[right_len - 1] == '.') {
        --right_len;
    }
    return left_len == right_len && strncasecmp(left, right, left_len) == 0;
}

static bool
dns_name_matches(const char *hostname, const char *pattern)
{
    size_t host_len = strlen(hostname);
    size_t pattern_len = strlen(pattern);
    size_t suffix_len;
    const char *first_dot;
    const char *suffix;

    if (strchr(pattern, '*') == NULL) {
        return dns_equal(hostname, host_len, pattern, pattern_len);
    }
    if (pattern_len < 3 || pattern[0] != '*' || pattern[1] != '.' ||
        strchr(pattern + 1, '*') != NULL) {
        return false;
    }
    suffix = pattern + 2;
    suffix_len = pattern_len - 2;
    first_dot = strchr(hostname, '.');
    if (first_dot == NULL || first_dot == hostname) {
        return false;
    }
    return strchr(hostname, '.') == first_dot &&
           dns_equal(first_dot + 1, host_len - (size_t)(first_dot + 1 - hostname),
                     suffix, suffix_len);
}

static bool
check_name(const char *hostname, const cert_chain_t *chain, char *reason, size_t reason_size)
{
    GENERAL_NAMES *names;
    int i;

    if (chain->count == 0) {
        snprintf(reason, reason_size, "the server sent no leaf certificate");
        return false;
    }
    names = X509_get_ext_d2i(chain->certs[0], NID_subject_alt_name, NULL, NULL);
    if (names == NULL) {
        snprintf(reason, reason_size, "the leaf certificate has no DNS subject alternative names");
        return false;
    }
    for (i = 0; i < sk_GENERAL_NAME_num(names); ++i) {
        GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
        if (name->type == GEN_DNS) {
            const unsigned char *value = ASN1_STRING_get0_data(name->d.dNSName);
            int length = ASN1_STRING_length(name->d.dNSName);
            if (length >= 0 && memchr(value, '\0', (size_t)length) == NULL &&
                dns_name_matches(hostname, (const char *)value)) {
                snprintf(reason, reason_size, "%s matches DNS SAN %.*s",
                         hostname, length, (const char *)value);
                GENERAL_NAMES_free(names);
                return true;
            }
        }
    }
    GENERAL_NAMES_free(names);
    snprintf(reason, reason_size, "host does not match any DNS subject alternative name");
    return false;
}

static bool
check_links(const cert_chain_t *chain, char *reason, size_t reason_size)
{
    size_t i;
    for (i = 0; i + 1 < chain->count; ++i) {
        EVP_PKEY *issuer_key;
        int verified;
        if (X509_NAME_cmp(X509_get_issuer_name(chain->certs[i]),
                          X509_get_subject_name(chain->certs[i + 1])) != 0) {
            snprintf(reason, reason_size, "certificate %zu issuer does not match certificate %zu subject",
                     i + 1, i + 2);
            return false;
        }
        issuer_key = X509_get_pubkey(chain->certs[i + 1]);
        if (issuer_key == NULL) {
            snprintf(reason, reason_size, "could not read certificate %zu public key", i + 2);
            return false;
        }
        verified = X509_verify(chain->certs[i], issuer_key);
        EVP_PKEY_free(issuer_key);
        if (verified != 1) {
            snprintf(reason, reason_size, "certificate %zu signature does not verify with certificate %zu",
                     i + 1, i + 2);
            return false;
        }
    }
    if (chain->count < 2) {
        snprintf(reason, reason_size, "no adjacent certificate links to verify");
    } else {
        snprintf(reason, reason_size, "all adjacent issuer names and signatures match");
    }
    return true;
}

static bool
check_trust_root(X509_STORE *store, const cert_chain_t *chain, char *reason, size_t reason_size)
{
    size_t i;
    for (i = 0; i < chain->count; ++i) {
        X509_STORE_CTX *context = X509_STORE_CTX_new();
        X509 *issuer = NULL;
        EVP_PKEY *issuer_key;
        bool trusted = false;

        if (context == NULL ||
            X509_STORE_CTX_init(context, store, chain->certs[i], NULL) != 1) {
            X509_STORE_CTX_free(context);
            snprintf(reason, reason_size, "could not search the system trust store");
            return false;
        }
        if (X509_STORE_CTX_get1_issuer(&issuer, context, chain->certs[i]) == 1 &&
            issuer != NULL) {
            issuer_key = X509_get_pubkey(issuer);
            if (issuer_key != NULL) {
                trusted = X509_NAME_cmp(X509_get_issuer_name(chain->certs[i]),
                                        X509_get_subject_name(issuer)) == 0 &&
                          X509_verify(chain->certs[i], issuer_key) == 1;
                EVP_PKEY_free(issuer_key);
            }
        }
        X509_free(issuer);
        X509_STORE_CTX_free(context);
        if (trusted) {
            snprintf(reason, reason_size,
                     "certificate %zu verifies to an issuer in the system trust store", i + 1);
            return true;
        }
    }
    snprintf(reason, reason_size, "no certificate in the chain is signed by a root in the system trust store");
    return false;
}

static void
print_check(const char *name, bool passed, const char *reason)
{
    if (passed) {
        printf("  %-7s ok - %s\n", name, reason);
    } else {
        printf("  %-7s FAIL - %s\n", name, reason);
    }
}

static bool
inspect_certificates(const char *hostname, const cert_chain_t *chain,
                     X509_STORE *store, long openssl_result)
{
    char reason[256];
    bool dates_ok;
    bool name_ok;
    bool links_ok;
    bool root_ok;
    bool overall;
    size_t i;

    printf("Certificate:\n");
    if (chain->count == 0) {
        printf("  No peer certificate was received.\n");
    } else {
        bool duration_ok;
        bool remaining_ok;
        double total_days = asn1_days_between(X509_get0_notBefore(chain->certs[0]),
                                              X509_get0_notAfter(chain->certs[0]),
                                              &duration_ok);
        ASN1_TIME *now = ASN1_TIME_set(NULL, time(NULL));
        double remaining_days = now == NULL ? 0.0 :
            asn1_days_between(now, X509_get0_notAfter(chain->certs[0]), &remaining_ok);
        if (now == NULL) {
            remaining_ok = false;
        }
        print_dns_names(chain->certs[0]);
        if (duration_ok && remaining_ok) {
            printf("  Validity: %.2f days total, %.2f days remaining\n",
                   total_days, remaining_days);
        } else {
            printf("  Validity: could not calculate\n");
        }
        ASN1_TIME_free(now);
        printf("  Chain (server order):\n");
        for (i = 0; i < chain->count; ++i) {
            char *subject = format_name(X509_get_subject_name(chain->certs[i]));
            char *issuer = format_name(X509_get_issuer_name(chain->certs[i]));
            printf("    [%zu] Subject: %s\n", i + 1, subject == NULL ? "(unavailable)" : subject);
            printf("        Issuer:  %s\n", issuer == NULL ? "(unavailable)" : issuer);
            free(subject);
            free(issuer);
        }
    }

    reason[0] = '\0';
    dates_ok = check_dates(chain, reason, sizeof(reason));
    print_check("dates", dates_ok, reason);
    reason[0] = '\0';
    name_ok = check_name(hostname, chain, reason, sizeof(reason));
    print_check("name", name_ok, reason);
    reason[0] = '\0';
    links_ok = check_links(chain, reason, sizeof(reason));
    print_check("links", links_ok, reason);
    reason[0] = '\0';
    root_ok = check_trust_root(store, chain, reason, sizeof(reason));
    print_check("root", root_ok, reason);

    if (openssl_result == X509_V_OK) {
        printf("  OpenSSL: ok (%s)\n", X509_verify_cert_error_string(openssl_result));
    } else {
        printf("  OpenSSL: FAIL (%s)\n", X509_verify_cert_error_string(openssl_result));
    }
    overall = dates_ok && name_ok && links_ok && root_ok;
    printf("  Overall: %s\n", overall ? "PASS" : "FAIL");
    return overall;
}

static void
format_sockaddr(const struct sockaddr *address, socklen_t address_length,
                char *host, size_t host_size, char *port, size_t port_size)
{
    int result = getnameinfo(address, address_length, host, (socklen_t)host_size,
                             port, (socklen_t)port_size,
                             NI_NUMERICHOST | NI_NUMERICSERV);
    if (result != 0) {
        snprintf(host, host_size, "?");
        snprintf(port, port_size, "?");
    }
}

static void
print_tuple(int fd, const struct sockaddr *remote, socklen_t remote_length)
{
    struct sockaddr_storage local;
    socklen_t local_length = sizeof(local);
    char local_host[HOST_BUFFER_SIZE];
    char local_port[SERVICE_BUFFER_SIZE];
    char remote_host[HOST_BUFFER_SIZE];
    char remote_port[SERVICE_BUFFER_SIZE];

    if (getsockname(fd, (struct sockaddr *)&local, &local_length) != 0) {
        snprintf(local_host, sizeof(local_host), "?");
        snprintf(local_port, sizeof(local_port), "?");
    } else {
        format_sockaddr((struct sockaddr *)&local, local_length,
                        local_host, sizeof(local_host), local_port, sizeof(local_port));
    }
    format_sockaddr(remote, remote_length, remote_host, sizeof(remote_host),
                    remote_port, sizeof(remote_port));
    if (strchr(local_host, ':') != NULL) {
        printf("    4-tuple: local=[%s]:%s remote=[%s]:%s\n",
               local_host, local_port, remote_host, remote_port);
    } else {
        printf("    4-tuple: local=%s:%s remote=%s:%s\n",
               local_host, local_port, remote_host, remote_port);
    }
}

static const char *
tls_group_name(SSL *ssl, char *fallback, size_t fallback_size)
{
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    int group = SSL_get_negotiated_group(ssl);
    const char *name = group == 0 ? NULL : SSL_group_to_name(ssl, group);
    if (name != NULL) {
        return name;
    }
    snprintf(fallback, fallback_size, "unknown");
#elif OPENSSL_VERSION_NUMBER >= 0x10101000L
    int group = SSL_get_shared_group(ssl, 0);
    switch (group) {
    case 19: snprintf(fallback, fallback_size, "secp192r1"); break;
    case 21: snprintf(fallback, fallback_size, "secp224r1"); break;
    case 23: snprintf(fallback, fallback_size, "secp256r1"); break;
    case 24: snprintf(fallback, fallback_size, "secp384r1"); break;
    case 25: snprintf(fallback, fallback_size, "secp521r1"); break;
    case 29: snprintf(fallback, fallback_size, "x25519"); break;
    case 30: snprintf(fallback, fallback_size, "x448"); break;
    case 256: snprintf(fallback, fallback_size, "ffdhe2048"); break;
    case 257: snprintf(fallback, fallback_size, "ffdhe3072"); break;
    case 258: snprintf(fallback, fallback_size, "ffdhe4096"); break;
    case 259: snprintf(fallback, fallback_size, "ffdhe6144"); break;
    case 260: snprintf(fallback, fallback_size, "ffdhe8192"); break;
    default: snprintf(fallback, fallback_size, "unknown (group id %d)", group); break;
    }
#else
    (void)ssl;
    snprintf(fallback, fallback_size, "unavailable");
#endif
    return fallback;
}

static void
print_ssl_error(const char *stage, int ssl_error)
{
    unsigned long error = ERR_get_error();
    if (error != 0) {
        char text[256];
        ERR_error_string_n(error, text, sizeof(text));
        fprintf(stderr, "    %s failed: %s\n", stage, text);
    } else {
        fprintf(stderr, "    %s failed (SSL error %d)\n", stage, ssl_error);
    }
}

static bool
run_trial(const target_t *target, int family, SSL_CTX *context,
          size_t trial, double *dns_ms, double *connect_ms,
          double *handshake_ms, cert_chain_t *chain, long *openssl_result)
{
    struct addrinfo hints;
    struct addrinfo *addresses = NULL;
    struct addrinfo *address;
    struct timespec start;
    struct timespec end;
    char dns_host[HOST_BUFFER_SIZE];
    char dns_port[SERVICE_BUFFER_SIZE];
    int gai_result;
    int fd = -1;
    int connect_result;
    SSL *ssl = NULL;
    bool success = false;

    printf("  Trial %zu:\n", trial);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    clock_gettime(CLOCK_MONOTONIC, &start);
    gai_result = getaddrinfo(target->host, target->port, &hints, &addresses);
    clock_gettime(CLOCK_MONOTONIC, &end);
    *dns_ms = elapsed_ms(&start, &end);
    if (gai_result != 0) {
        fprintf(stderr, "    DNS lookup failed for %s: %s\n",
                target->host, gai_strerror(gai_result));
        return false;
    }
    if (addresses == NULL) {
        fprintf(stderr, "    DNS lookup for %s returned no addresses\n", target->host);
        return false;
    }
    format_sockaddr(addresses->ai_addr, (socklen_t)addresses->ai_addrlen,
                    dns_host, sizeof(dns_host), dns_port, sizeof(dns_port));
    if (strchr(dns_host, ':') != NULL) {
        printf("    DNS: %.3f ms for %s -> [%s]:%s\n",
               *dns_ms, target->host, dns_host, dns_port);
    } else {
        printf("    DNS: %.3f ms for %s -> %s:%s\n",
               *dns_ms, target->host, dns_host, dns_port);
    }

    address = addresses;
    fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) {
        fprintf(stderr, "    could not create a TCP socket: %s\n", strerror(errno));
        freeaddrinfo(addresses);
        return false;
    }
    clock_gettime(CLOCK_MONOTONIC, &start);
    connect_result = connect(fd, address->ai_addr, (socklen_t)address->ai_addrlen);
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (connect_result != 0) {
        fprintf(stderr, "    TCP connect to %s:%s failed: %s\n",
                dns_host, dns_port, strerror(errno));
        close(fd);
        freeaddrinfo(addresses);
        return false;
    }
    *connect_ms = elapsed_ms(&start, &end);
    printf("    Connect: %.3f ms\n", *connect_ms);
    print_tuple(fd, address->ai_addr, (socklen_t)address->ai_addrlen);

    ssl = SSL_new(context);
    if (ssl == NULL || SSL_set_fd(ssl, fd) != 1 ||
        SSL_set_tlsext_host_name(ssl, target->host) != 1 ||
        SSL_set1_host(ssl, target->host) != 1) {
        fprintf(stderr, "    could not configure TLS for %s\n", target->host);
        ERR_print_errors_fp(stderr);
        goto cleanup;
    }
    clock_gettime(CLOCK_MONOTONIC, &start);
    int handshake_result = SSL_connect(ssl);
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (handshake_result != 1) {
        print_ssl_error("TLS handshake", SSL_get_error(ssl, handshake_result));
        goto cleanup;
    }
    *handshake_ms = elapsed_ms(&start, &end);
    printf("    Handshake: %.3f ms; TLS %s; cipher %s; group %s\n",
           *handshake_ms, SSL_get_version(ssl), SSL_get_cipher_name(ssl),
           tls_group_name(ssl, dns_host, sizeof(dns_host)));
    *openssl_result = SSL_get_verify_result(ssl);
    if (!copy_peer_chain(ssl, chain)) {
        fprintf(stderr, "    could not retain the peer certificate chain\n");
        goto cleanup;
    }
    success = true;

cleanup:
    SSL_free(ssl);
    close(fd);
    freeaddrinfo(addresses);
    return success;
}

int
main(int argc, char **argv)
{
    int family = AF_UNSPEC;
    int option;
    long trials_long = 1;
    int trials;
    target_t *targets;
    int target_count;
    int i;
    int exit_status = 0;
    SSL_CTX *context;
    bool trust_paths_loaded;

    setvbuf(stdout, NULL, _IOLBF, 0);
    opterr = 0;
    while ((option = getopt(argc, argv, "46n:")) != -1) {
        switch (option) {
        case '4':
            if (family == AF_INET6) {
                fprintf(stderr, "tlscheck: -4 and -6 cannot be used together\n");
                usage(stderr);
                return 1;
            }
            family = AF_INET;
            break;
        case '6':
            if (family == AF_INET) {
                fprintf(stderr, "tlscheck: -4 and -6 cannot be used together\n");
                usage(stderr);
                return 1;
            }
            family = AF_INET6;
            break;
        case 'n': {
            char *end = NULL;
            const char *digit;
            bool digits_only = *optarg != '\0';
            for (digit = optarg; *digit != '\0'; ++digit) {
                if (*digit < '0' || *digit > '9') {
                    digits_only = false;
                    break;
                }
            }
            errno = 0;
            trials_long = strtol(optarg, &end, 10);
            if (!digits_only || errno != 0 || *end != '\0' ||
                trials_long < 1 || trials_long > INT_MAX) {
                fprintf(stderr, "tlscheck: invalid trial count: %s\n", optarg);
                usage(stderr);
                return 1;
            }
            break;
        }
        default:
            if (optopt == 'n') {
                fprintf(stderr, "tlscheck: missing argument for -n\n");
            } else if (optopt != 0) {
                fprintf(stderr, "tlscheck: invalid option -%c\n", optopt);
            } else {
                fprintf(stderr, "tlscheck: invalid option\n");
            }
            usage(stderr);
            return 1;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "tlscheck: at least one target is required\n");
        usage(stderr);
        return 1;
    }
    trials = (int)trials_long;
    target_count = argc - optind;
    targets = calloc((size_t)target_count, sizeof(*targets));
    if (targets == NULL) {
        fprintf(stderr, "tlscheck: out of memory\n");
        return 1;
    }
    for (i = 0; i < target_count; ++i) {
        if (!parse_target(argv[optind + i], &targets[i])) {
            fprintf(stderr, "tlscheck: malformed target: %s\n", argv[optind + i]);
            usage(stderr);
            while (i >= 0) {
                free(targets[i].host);
                free(targets[i].port);
                --i;
            }
            free(targets);
            return 1;
        }
    }

    context = SSL_CTX_new(TLS_client_method());
    if (context == NULL) {
        fprintf(stderr, "tlscheck: could not initialize OpenSSL\n");
        ERR_print_errors_fp(stderr);
        for (i = 0; i < target_count; ++i) {
            free(targets[i].host);
            free(targets[i].port);
        }
        free(targets);
        return 1;
    }
    SSL_CTX_set_verify(context, SSL_VERIFY_NONE, NULL);
    trust_paths_loaded = SSL_CTX_set_default_verify_paths(context) == 1;

    for (i = 0; i < target_count; ++i) {
        double *connect_times = calloc((size_t)trials, sizeof(*connect_times));
        double *handshake_times = calloc((size_t)trials, sizeof(*handshake_times));
        size_t connect_count = 0;
        size_t handshake_count = 0;
        bool trial_failed = false;
        bool checks_passed = false;
        bool did_handshake = false;
        long openssl_result = X509_V_OK;
        cert_chain_t chain = { NULL, 0 };
        int trial;

        printf("%s:%s\n", targets[i].host, targets[i].port);
        if (connect_times == NULL || handshake_times == NULL) {
            fprintf(stderr, "tlscheck: out of memory while preparing trials\n");
            free(connect_times);
            free(handshake_times);
            exit_status = 1;
            continue;
        }
        for (trial = 1; trial <= trials; ++trial) {
            double dns_ms = 0.0;
            double connect_ms = -1.0;
            double handshake_ms = -1.0;
            bool succeeded = run_trial(&targets[i], family, context, (size_t)trial,
                                       &dns_ms, &connect_ms, &handshake_ms,
                                       &chain, &openssl_result);
            if (connect_ms >= 0.0) {
                connect_times[connect_count++] = connect_ms;
            }
            if (handshake_ms >= 0.0) {
                handshake_times[handshake_count++] = handshake_ms;
            }
            if (succeeded) {
                did_handshake = true;
            } else {
                trial_failed = true;
            }
        }
        if (did_handshake) {
            checks_passed = inspect_certificates(targets[i].host, &chain,
                                                  SSL_CTX_get_cert_store(context),
                                                  openssl_result);
        } else {
            printf("  Certificate checks skipped: no TLS handshake succeeded.\n");
        }
        if (connect_count > 0) {
            double min_connect = connect_times[0];
            size_t j;
            for (j = 1; j < connect_count; ++j) {
                if (connect_times[j] < min_connect) {
                    min_connect = connect_times[j];
                }
            }
            printf("  Connect time: min %.3f ms, median %.3f ms (%zu successful)\n",
                   min_connect, median(connect_times, connect_count), connect_count);
        } else {
            printf("  Connect time: no successful connections\n");
        }
        if (handshake_count > 0) {
            double min_handshake = handshake_times[0];
            size_t j;
            for (j = 1; j < handshake_count; ++j) {
                if (handshake_times[j] < min_handshake) {
                    min_handshake = handshake_times[j];
                }
            }
            printf("  Handshake time: min %.3f ms, median %.3f ms (%zu successful)\n",
                   min_handshake, median(handshake_times, handshake_count), handshake_count);
        } else {
            printf("  Handshake time: no successful handshakes\n");
        }
        if (!trust_paths_loaded) {
            fprintf(stderr, "tlscheck: warning: OpenSSL could not load default trust paths\n");
        }
        if (trial_failed) {
            exit_status = 1;
        } else if (!checks_passed && exit_status == 0) {
            exit_status = 2;
        }
        free_chain(&chain);
        free(connect_times);
        free(handshake_times);
        free(targets[i].host);
        free(targets[i].port);
    }
    free(targets);
    SSL_CTX_free(context);
    return exit_status;
}
