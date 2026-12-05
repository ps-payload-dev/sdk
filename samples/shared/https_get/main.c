/* Copyright (C) 2024 John Törnblom

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if defined(__PROSPERO__)
#include <ps5/klog.h>
#else
#include <ps4/klog.h>
#endif

// log to stdout and to the klog, the payload output does not always reach it
#define LOG(...)                                                               \
  do {                                                                         \
    printf(__VA_ARGS__);                                                       \
    printf("\n");                                                              \
    klog_printf(__VA_ARGS__);                                                  \
    klog_printf("\n");                                                         \
  } while (0)

// the sce libraries return a negative error code, not an errno
#define STEP(var, call)                                                        \
  do {                                                                         \
    (var) = (call);                                                            \
    if ((var) < 0) {                                                           \
      LOG("[-] %s failed: 0x%08x", #call, (unsigned)(var));                    \
      return -1;                                                               \
    }                                                                          \
    LOG("[+] %s = %d", #call, (int)(var));                                     \
  } while (0)

#define CLEANUP(call)                                                          \
  do {                                                                         \
    int r_ = (call);                                                           \
    if (r_) {                                                                  \
      LOG("[-] %s failed: 0x%08x", #call, (unsigned)r_);                       \
    }                                                                          \
  } while (0)

// Fetches an https page without verifying the server certificate, like
// curl -k, see http_init(). To verify it, load the root certificates you trust
// with sceHttpsLoadCert() instead of setting the ssl callback; the library
// takes each root as a separate PEM encoded entry and refuses DER.
#define URL "https://github.com"

// github.com sends response headers larger than the default buffer
#define HEADER_MAX 0x10000

#if defined(__PROSPERO__)
int sceNetInit();
int sceNetPoolCreate(const char *, int, int);
int sceNetPoolDestroy(int);
int sceSslInit(size_t);
int sceSslTerm(int);
int sceHttpInit(int, int, size_t);
int sceHttpTerm(int);
int sceHttpsSetSslCallback(int, void *, void *);
int sceHttpSetResponseHeaderMaxSize(int, size_t);
int sceHttpCreateTemplate(int, const char *, int, int);
int sceHttpDeleteTemplate(int);
int sceHttpCreateConnectionWithURL(int, const char *, int);
int sceHttpDeleteConnection(int);
int sceHttpCreateRequestWithURL(int, int, const char *, uint64_t);
int sceHttpDeleteRequest(int);
int sceHttpSendRequest(int, const void *, size_t);
int sceHttpGetStatusCode(int, int *);
int sceHttpReadData(int, void *, size_t);
#else
int sceSysmoduleLoadModuleInternal(uint32_t);
int sceKernelDlsym(int, const char *, void **);
#endif

#define SCE_HTTP_VERSION_1_1 2
#define SCE_HTTP_METHOD_GET 0

static struct {
  int (*net_init)(void);
  int (*net_pool_create)(const char *, int, int);
  int (*net_pool_destroy)(int);
  int (*ssl_init)(size_t);
  int (*ssl_term)(int);
  int (*http_init)(int, int, size_t);
  int (*http_term)(int);
  int (*set_ssl_callback)(int, void *, void *);
  int (*set_header_max)(int, size_t);
  int (*create_template)(int, const char *, int, int);
  int (*delete_template)(int);
  int (*create_connection)(int, const char *, int);
  int (*delete_connection)(int);
  int (*create_request)(int, int, const char *, uint64_t);
  int (*delete_request)(int);
  int (*send_request)(int, const void *, size_t);
  int (*get_status)(int, int *);
  int (*read_data)(int, void *, size_t);
} api;

static int g_libnetMemId = -1;
static int g_libsslCtxId = -1;
static int g_libhttpCtxId = -1;
static int g_tmplId = -1;
static int g_connId = -1;
static int g_reqId = -1;

// accepts every certificate, which is what turns the check off
static int ssl_callback(void) {
  return 0;
}

#if !defined(__PROSPERO__)
static void *find_symbol(const char *name) {
  void *addr = NULL;

  for (int handle = 1; handle < 200; handle++) {
    sceKernelDlsym(handle, name, &addr);
    if (addr) {
      return addr;
    }
  }

  return NULL;
}
#endif

// On PS4 the net, netctl, ssl and http libraries must be loaded by the system
// module loader. Linking against their stubs leaves libSceSsl out of the
// process, and every https request then fails with SCE_SSL_ERROR_INVALID_ID
// (0x8095f006). The symbols are looked up in whichever loaded module has them.
static int load_api(void) {
#if defined(__PROSPERO__)
  api.net_init = sceNetInit;
  api.net_pool_create = sceNetPoolCreate;
  api.net_pool_destroy = sceNetPoolDestroy;
  api.ssl_init = sceSslInit;
  api.ssl_term = sceSslTerm;
  api.http_init = sceHttpInit;
  api.http_term = sceHttpTerm;
  api.set_ssl_callback = sceHttpsSetSslCallback;
  api.set_header_max = sceHttpSetResponseHeaderMaxSize;
  api.create_template = sceHttpCreateTemplate;
  api.delete_template = sceHttpDeleteTemplate;
  api.create_connection = sceHttpCreateConnectionWithURL;
  api.delete_connection = sceHttpDeleteConnection;
  api.create_request = sceHttpCreateRequestWithURL;
  api.delete_request = sceHttpDeleteRequest;
  api.send_request = sceHttpSendRequest;
  api.get_status = sceHttpGetStatusCode;
  api.read_data = sceHttpReadData;
#else
  static const uint32_t modules[] = {0x8000001c, 0x80000009, 0x8000000b,
                                     0x8000000a};

  for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
    if (sceSysmoduleLoadModuleInternal(modules[i])) {
      LOG("[-] sysmodule 0x%x did not load", modules[i]);
    }
  }

#define REQUIRE(field, name)                                                   \
  do {                                                                         \
    *(void **)&api.field = find_symbol(name);                                  \
    if (!api.field) {                                                          \
      LOG("[-] %s is missing", name);                                          \
      return -1;                                                               \
    }                                                                          \
  } while (0)

  REQUIRE(net_init, "sceNetInit");
  REQUIRE(net_pool_create, "sceNetPoolCreate");
  REQUIRE(net_pool_destroy, "sceNetPoolDestroy");
  REQUIRE(ssl_init, "sceSslInit");
  REQUIRE(ssl_term, "sceSslTerm");
  REQUIRE(http_init, "sceHttpInit");
  REQUIRE(http_term, "sceHttpTerm");
  REQUIRE(set_ssl_callback, "sceHttpsSetSslCallback");
  REQUIRE(set_header_max, "sceHttpSetResponseHeaderMaxSize");
  REQUIRE(create_template, "sceHttpCreateTemplate");
  REQUIRE(delete_template, "sceHttpDeleteTemplate");
  REQUIRE(create_connection, "sceHttpCreateConnectionWithURL");
  REQUIRE(delete_connection, "sceHttpDeleteConnection");
  REQUIRE(create_request, "sceHttpCreateRequestWithURL");
  REQUIRE(delete_request, "sceHttpDeleteRequest");
  REQUIRE(send_request, "sceHttpSendRequest");
  REQUIRE(get_status, "sceHttpGetStatusCode");
  REQUIRE(read_data, "sceHttpReadData");
#undef REQUIRE
#endif

  return 0;
}

static int http_init(const char *agent, const char *url) {
  int r;

  if (load_api()) {
    return -1;
  }

  STEP(r, api.net_init());
  // sceNetCtlInit() does not return when called from this payload, and the
  // console already has it initialized, so it is left out
  STEP(g_libnetMemId, api.net_pool_create("https_get", 128 * 1024, 0));
  STEP(g_libsslCtxId, api.ssl_init(512 * 1024));
  STEP(g_libhttpCtxId,
       api.http_init(g_libnetMemId, g_libsslCtxId, 512 * 1024));
  STEP(g_tmplId, api.create_template(g_libhttpCtxId, agent,
                                     SCE_HTTP_VERSION_1_1, 1));
  STEP(r, api.set_header_max(g_tmplId, HEADER_MAX));
  if (!strncmp(url, "https:", 6)) {
    STEP(r, api.set_ssl_callback(g_tmplId, ssl_callback, NULL));
  }
  STEP(g_connId, api.create_connection(g_tmplId, url, 0));
  STEP(g_reqId,
       api.create_request(g_connId, SCE_HTTP_METHOD_GET, url, 0));
  return 0;
}

static int https_get(void) {
  char buf[0x1000];
  int length = -1;
  int status = -1;
  int total = 0;
  int r;

  STEP(r, api.send_request(g_reqId, NULL, 0));
  STEP(r, api.get_status(g_reqId, &status));
  LOG("[+] HTTP status: %d", status);

  if (status == 200) {
    while ((length = api.read_data(g_reqId, buf, sizeof(buf) - 1)) > 0) {
      buf[length] = 0;
      total += length;
      if (total == length) {
        // first chunk only, enough to see that the body is right
        LOG("[+] body starts: %.80s", buf);
      }
    }
    if (length < 0) {
      LOG("[-] sceHttpReadData failed: 0x%08x", (unsigned)length);
      return -1;
    }
    LOG("[+] read %d bytes", total);
  }

  return status;
}

static void http_fini(void) {
  if (!api.http_term) {
    return;
  }
  if (g_reqId >= 0)
    CLEANUP(api.delete_request(g_reqId));
  if (g_connId >= 0)
    CLEANUP(api.delete_connection(g_connId));
  if (g_tmplId >= 0)
    CLEANUP(api.delete_template(g_tmplId));
  if (g_libhttpCtxId >= 0)
    CLEANUP(api.http_term(g_libhttpCtxId));
  if (g_libsslCtxId >= 0)
    CLEANUP(api.ssl_term(g_libsslCtxId));
  if (g_libnetMemId >= 0)
    CLEANUP(api.net_pool_destroy(g_libnetMemId));
}

int main() {
  int error = 0;

  LOG("[*] https_get starting");

  if (!(error = http_init("https_get/1.0", URL))) {
    error = https_get();
  }

  http_fini();

  LOG("[*] https_get done, result %d", error);

  return error;
}
