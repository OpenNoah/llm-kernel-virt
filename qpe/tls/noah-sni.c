/*
 * libnoah-sni.so - host name lookup for TLS SNI in vendor apps.
 *
 * Preloaded (LD_PRELOAD) into the Noah QPE session. Wraps getaddrinfo()
 * and remembers, for each resolved address, the host name it was resolved
 * from. The compat libssl (OpenSSL 1.0.2 built with NOAH_COMPAT) calls
 * noah_sni_host() at SSL_connect() time to find the server name for the
 * socket's peer address when the application (KDE3 KSSL) did not set one.
 *
 * Nothing else is changed: getaddrinfo() returns exactly what libc returns.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <netdb.h>
#include <pthread.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define NOAH_SNI_SLOTS  64
#define NOAH_SNI_HOSTLEN 256

struct noah_sni_ent {
    int family;
    unsigned char addr[16];     /* IPv4 (4 bytes) or IPv6 (16 bytes) */
    char host[NOAH_SNI_HOSTLEN];
};

static struct noah_sni_ent noah_sni_tab[NOAH_SNI_SLOTS];
static unsigned int noah_sni_next;
static pthread_mutex_t noah_sni_lock = PTHREAD_MUTEX_INITIALIZER;

typedef int (*getaddrinfo_fn)(const char *, const char *,
                              const struct addrinfo *, struct addrinfo **);

/* address bytes of @sa, or NULL for other families */
static const unsigned char *noah_sni_addr(const struct sockaddr *sa,
                                          int *len)
{
    if (sa->sa_family == AF_INET) {
        *len = 4;
        return (const unsigned char *)
            &((const struct sockaddr_in *)sa)->sin_addr;
    }
    if (sa->sa_family == AF_INET6) {
        *len = 16;
        return (const unsigned char *)
            &((const struct sockaddr_in6 *)sa)->sin6_addr;
    }
    return NULL;
}

/* a literal address is not a server name (RFC 6066: no IP literals) */
static int noah_sni_is_literal(const char *node)
{
    unsigned char buf[16];

    return inet_pton(AF_INET, node, buf) == 1 ||
           inet_pton(AF_INET6, node, buf) == 1;
}

static void noah_sni_record(const char *node, const struct addrinfo *res)
{
    size_t n = strlen(node);

    if (n == 0 || n >= NOAH_SNI_HOSTLEN || noah_sni_is_literal(node))
        return;
    pthread_mutex_lock(&noah_sni_lock);
    for (; res; res = res->ai_next) {
        const unsigned char *a;
        struct noah_sni_ent *e;
        int len, i;

        if (!res->ai_addr || !(a = noah_sni_addr(res->ai_addr, &len)))
            continue;
        /* update an existing entry for the address, else take a slot */
        e = NULL;
        for (i = 0; i < NOAH_SNI_SLOTS; i++) {
            if (noah_sni_tab[i].family == res->ai_addr->sa_family &&
                !memcmp(noah_sni_tab[i].addr, a, len)) {
                e = &noah_sni_tab[i];
                break;
            }
        }
        if (!e)
            e = &noah_sni_tab[noah_sni_next++ % NOAH_SNI_SLOTS];
        e->family = res->ai_addr->sa_family;
        memcpy(e->addr, a, len);
        memcpy(e->host, node, n + 1);
    }
    pthread_mutex_unlock(&noah_sni_lock);
}

static getaddrinfo_fn noah_sni_real_gai;

/*
 * Look libc's getaddrinfo() up in libc itself, once at load time. Not
 * with RTLD_NEXT: on MIPS an undefined symbol that has a lazy-binding
 * stub (st_value != 0) counts as a definition for dlsym(), so RTLD_NEXT
 * returns the stub of the next library that imports getaddrinfo (e.g.
 * Konqueror's libkonqe), and that stub binds back to this wrapper.
 */
__attribute__((constructor))
static void noah_sni_init(void)
{
    void *libc = dlopen("libc.so.6", RTLD_LAZY | RTLD_NOLOAD);

    if (libc)
        noah_sni_real_gai = (getaddrinfo_fn)dlsym(libc, "getaddrinfo");
}

int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res)
{
    int rc;

    if (!noah_sni_real_gai)
        return EAI_SYSTEM;
    rc = noah_sni_real_gai(node, service, hints, res);
    if (rc == 0 && node && res && *res)
        noah_sni_record(node, *res);
    return rc;
}

/*
 * Host name last resolved to the address in @sa, copied to @buf.
 * Returns 0 on success, -1 if unknown.
 */
int noah_sni_host(const struct sockaddr *sa, socklen_t salen, char *buf,
                  size_t size)
{
    const unsigned char *a;
    int len, i, rc = -1;

    (void)salen;
    if (!sa || !buf || !size || !(a = noah_sni_addr(sa, &len)))
        return -1;
    pthread_mutex_lock(&noah_sni_lock);
    for (i = 0; i < NOAH_SNI_SLOTS; i++) {
        const struct noah_sni_ent *e = &noah_sni_tab[i];

        if (e->family == sa->sa_family && !memcmp(e->addr, a, len) &&
            strlen(e->host) < size) {
            strcpy(buf, e->host);
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&noah_sni_lock);
    return rc;
}
