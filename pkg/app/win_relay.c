#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <stdlib.h>
#include <string.h>

typedef struct br_relay br_relay;
typedef struct br_conn br_conn;
typedef int (*br_rule)(void *, unsigned, const char *, int, const struct sockaddr *);

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef NS_DNS
#define NS_DNS 1
#endif

int br_check_self = 1; // the test of this file alone turns it off: its public servers are local ones
int br_lookup_ms = 10000;
int br_total_ms = 30000;
int br_next_ms = 250;
int (*br_test_lookup)(const char *, struct sockaddr_storage *, int) = NULL;

#define BR_BUF 65536
enum { OP_ADD = 1, OP_WAIT, OP_RECV, OP_SEND, OP_DNS, OP_CONNECT, OP_ANSWER };
#define STOP_KEY ((ULONG_PTR)1)
#define MSG_KEY ((ULONG_PTR)2)
enum { ST_NEW = 0, ST_LOOKUP, ST_CONNECTING, ST_ANSWERING, ST_COPYING };
enum { MODE_RAW = 0, MODE_OPEN, MODE_LINK };

typedef struct br_op {
  OVERLAPPED ov;
  int kind;
  br_conn *c;
  int dir;
  int idx;
} br_op;

struct br_conn {
  br_relay *r;
  br_conn *prev, *next;
  SOCKET s[2];
  char *buf[2];
  int len[2], off[2], done[2];
  int pending, closing;
  br_op op[2], add, dns, ans, con[16];
  int mode, state, owner, owner_counted;
  br_rule rule;
  void *ctx;
  char name[254];
  WCHAR wname[254];
  int port;
  struct sockaddr_storage addr[16];
  int naddr, next_idx;
  SOCKET trys[16];
  int try_local[16];
  int local_flag, any_allowed, last_err, cpending, got_success;
  int lookup_sim, lookup_pending, lookup_timedout;
  DWORD created, lookup_due, total_due, next_start;
  PADDRINFOEXW dns_result;
  HANDLE dns_handle;
  BYTE ansbuf[24];
  int answer_status;
};

typedef struct br_owner { unsigned owner; int count; } br_owner;

struct br_relay {
  HANDLE port, thread;
  volatile LONG count;
  int stopping;
  br_conn *head;
  CRITICAL_SECTION lock;
  br_owner *own;
  int nown;
};

typedef struct br_msg {
  OVERLAPPED ov;
  unsigned owner;
  int only_local;
} br_msg;

static LPFN_CONNECTEX g_connectex;
// Ends the connections of an owner: 0 all, 1 those to local addresses. 2 only frees what has ended.
void br_end(br_relay *r, unsigned owner, int only_local);
// Not declared by every compiler's headers. Without it a lookup ends by itself.
static INT (WSAAPI *g_cancel)(LPHANDLE handle);
static VOID CALLBACK dns_done(DWORD err, DWORD bytes, LPWSAOVERLAPPED ov);

// Counts one more connection. 0 when the owner already has far too many queued, or no memory is left.
// An owner that isn't counted would look finished while its rule can still be called, so then nothing is opened.
static int inc_owner(br_relay *r, unsigned owner) {
  int i, at = -1, ok = 0;
  EnterCriticalSection(&r->lock);
  for (i = 0; i < r->nown; i++) {
    if (r->own[i].count && r->own[i].owner == owner) { at = i; break; }
    if (!r->own[i].count && at < 0) at = i;
  }
  if (at < 0) {
    br_owner *more = (br_owner *)realloc(r->own, (size_t)(r->nown + 64) * sizeof(*more));
    if (more) {
      memset(more + r->nown, 0, 64 * sizeof(*more));
      r->own = more;
      at = r->nown;
      r->nown += 64;
    }
  }
  if (at >= 0 && r->own[at].count < 512) {
    r->own[at].owner = owner;
    r->own[at].count++;
    ok = 1;
  }
  LeaveCriticalSection(&r->lock);
  return ok;
}

static void dec_owner(br_relay *r, unsigned owner) {
  int i;
  EnterCriticalSection(&r->lock);
  for (i = 0; i < r->nown; i++)
    if (r->own[i].count && r->own[i].owner == owner) { r->own[i].count--; break; }
  LeaveCriticalSection(&r->lock);
}

int br_owned(br_relay *r, unsigned owner) {
  int i, n = 0;
  if (!r) return 0;
  EnterCriticalSection(&r->lock);
  for (i = 0; i < r->nown; i++)
    if (r->own[i].count && r->own[i].owner == owner) { n = r->own[i].count; break; }
  LeaveCriticalSection(&r->lock);
  return n;
}

static void init_trys(br_conn *c) {
  int i;
  for (i = 0; i < 16; i++) { c->trys[i] = INVALID_SOCKET; c->try_local[i] = 0; }
}

static void close_trys(br_conn *c) {
  int i;
  for (i = 0; i < 16; i++)
    if (c->trys[i] != INVALID_SOCKET) { closesocket(c->trys[i]); c->trys[i] = INVALID_SOCKET; }
}

static void cancel_lookup(br_conn *c) {
  if (c->lookup_pending && c->dns_handle) {
    if (g_cancel) g_cancel(&c->dns_handle);
    c->dns_handle = NULL;
  }
}

static void conn_close(br_conn *c, int reset) {
  int i;
  if (c->closing) return;
  c->closing = 1;
  cancel_lookup(c);
  close_trys(c);
  for (i = 0; i < 2; i++) {
    SOCKET s = c->s[i];
    if (s != INVALID_SOCKET) {
      if (reset) {
        struct linger L;
        L.l_onoff = (u_short)1;
        L.l_linger = (u_short)0;
        setsockopt(s, SOL_SOCKET, SO_LINGER, (const char *)&L, (int)sizeof L);
      }
      closesocket(s);
      c->s[i] = INVALID_SOCKET;
    }
  }
}

static void conn_fail(br_conn *c) { conn_close(c, 1); }

static void conn_free(br_relay *r, br_conn *c) {
  if (c->prev) c->prev->next = c->next; else r->head = c->next;
  if (c->next) c->next->prev = c->prev;
  if (c->owner_counted) dec_owner(r, c->owner);
  if (c->dns_result) { FreeAddrInfoExW(c->dns_result); c->dns_result = NULL; }
  InterlockedDecrement(&r->count);
  free(c->buf[0]);
  free(c->buf[1]);
  free(c);
}

static void maybe_free(br_relay *r, br_conn *c) {
  if (c->closing && c->pending == 0) conn_free(r, c);
}

static void start_recv(br_conn *c, int dir, int ready) {
  WSABUF wb;
  DWORD flags = 0, bytes;
  u_long there = 0;
  int rc;
  if (c->closing) return;
  if (!ready && ioctlsocket(c->s[dir], FIONREAD, &there) == 0 && there > 0) ready = 1;
  if (ready && !c->buf[dir]) {
    c->buf[dir] = (char *)malloc(BR_BUF);
    if (!c->buf[dir]) { conn_fail(c); return; }
  } else if (!ready) {
    free(c->buf[dir]);
    c->buf[dir] = NULL;
  }
  c->op[dir].kind = ready ? OP_RECV : OP_WAIT;
  c->op[dir].c = c;
  c->op[dir].dir = dir;
  wb.buf = c->buf[dir];
  wb.len = ready ? BR_BUF : 0;
  c->pending++;
  rc = WSARecv(c->s[dir], &wb, 1, &bytes, &flags, &c->op[dir].ov, NULL);
  if (rc == SOCKET_ERROR) {
    int e = WSAGetLastError();
    if (e != WSA_IO_PENDING) { c->pending--; conn_fail(c); }
  }
}

static void start_send(br_conn *c, int dir, int off, int len) {
  WSABUF wb;
  DWORD bytes;
  int rc;
  if (c->closing) return;
  c->op[dir].kind = OP_SEND;
  c->op[dir].c = c;
  c->op[dir].dir = dir;
  wb.buf = c->buf[dir] + off;
  wb.len = (ULONG)len;
  c->pending++;
  rc = WSASend(c->s[dir ^ 1], &wb, 1, &bytes, 0, &c->op[dir].ov, NULL);
  if (rc == SOCKET_ERROR) {
    int e = WSAGetLastError();
    if (e != WSA_IO_PENDING) { c->pending--; conn_fail(c); }
  }
}

static void start_copy(br_conn *c) {
  c->state = ST_COPYING;
  start_recv(c, 0, 0);
  start_recv(c, 1, 0);
}

static int salen(const struct sockaddr_storage *a) {
  return a->ss_family == AF_INET ? (int)sizeof(struct sockaddr_in) : (int)sizeof(struct sockaddr_in6);
}

static void set_port(struct sockaddr_storage *a, int port) {
  if (a->ss_family == AF_INET) ((struct sockaddr_in *)a)->sin_port = htons((u_short)port);
  else if (a->ss_family == AF_INET6) ((struct sockaddr_in6 *)a)->sin6_port = htons((u_short)port);
}

static int ci_match(const char *s, size_t n, const char *lit) {
  size_t m = strlen(lit), i;
  if (n != m) return 0;
  for (i = 0; i < n; i++) {
    char a = s[i], b = lit[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    if (a != b) return 0;
  }
  return 1;
}

static int is_localhost_name(const char *s) {
  size_t n = strlen(s);
  if (n > 0 && s[n - 1] == '.') n--;
  if (ci_match(s, n, "localhost")) return 1;
  if (n >= 10 && ci_match(s + n - 10, 10, ".localhost")) return 1;
  return 0;
}

// A name whose last part is a number (1.1, 0x7f.1, 2130706433) means an IPv4 address to some resolvers.
static int is_weird_name(const char *s) {
  size_t n = strlen(s), at, i;
  int hex;
  if (n > 0 && s[n - 1] == '.') n--;
  for (at = n; at > 0 && s[at - 1] != '.'; at--) {}
  if (at == n) return 1;
  hex = n - at >= 2 && s[at] == '0' && (s[at + 1] == 'x' || s[at + 1] == 'X');
  for (i = hex ? at + 2 : at; i < n; i++) {
    char ch = s[i];
    if (ch >= '0' && ch <= '9') continue;
    if (hex && ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))) continue;
    return 0;
  }
  return 1;
}

static void order_addrs(br_conn *c) {
  struct sockaddr_storage v4[16], v6[16], out[16];
  int n4 = 0, n6 = 0, i, j = 0, k = 0, start6;
  for (i = 0; i < c->naddr; i++) {
    if (c->addr[i].ss_family == AF_INET) v4[n4++] = c->addr[i];
    else if (c->addr[i].ss_family == AF_INET6) v6[n6++] = c->addr[i];
  }
  start6 = (c->naddr > 0 && c->addr[0].ss_family == AF_INET6);
  i = 0;
  while (i < n6 || j < n4) {
    if (start6) {
      if (i < n6) out[k++] = v6[i++];
      if (j < n4) out[k++] = v4[j++];
    } else {
      if (j < n4) out[k++] = v4[j++];
      if (i < n6) out[k++] = v6[i++];
    }
  }
  c->naddr = k;
  if (k) memcpy(c->addr, out, (size_t)k * sizeof(out[0]));
}

static void begin_connect(br_conn *c);

static void send_answer(br_conn *c, int status, int fam, int port, const struct sockaddr *sa, DWORD err) {
  WSABUF wb;
  DWORD bytes;
  int rc, i;
  if (c->closing) return;
  memset(c->ansbuf, 0, 24);
  c->ansbuf[0] = (BYTE)status;
  c->ansbuf[1] = (BYTE)fam;
  c->ansbuf[2] = (BYTE)(port & 255);
  c->ansbuf[3] = (BYTE)((port >> 8) & 255);
  if (status == 0 && sa) {
    if (fam == 4 && sa->sa_family == AF_INET)
      memcpy(c->ansbuf + 4, &((const struct sockaddr_in *)sa)->sin_addr, 4);
    else if (fam == 6 && sa->sa_family == AF_INET6)
      memcpy(c->ansbuf + 4, &((const struct sockaddr_in6 *)sa)->sin6_addr, 16);
  }
  for (i = 0; i < 4; i++) c->ansbuf[20 + i] = (BYTE)((err >> (8 * i)) & 255);
  c->state = ST_ANSWERING;
  c->answer_status = status;
  if (status != 0) close_trys(c);
  c->ans.kind = OP_ANSWER;
  c->ans.c = c;
  c->ans.dir = -1;
  wb.buf = (char *)c->ansbuf;
  wb.len = 24;
  c->pending++;
  rc = WSASend(c->s[0], &wb, 1, &bytes, 0, &c->ans.ov, NULL);
  if (rc == SOCKET_ERROR) {
    int e = WSAGetLastError();
    if (e != WSA_IO_PENDING) { c->pending--; conn_close(c, 0); }
  }
}

static void finish_connect_fail(br_conn *c) {
  if (c->closing) return;
  if (c->mode == MODE_LINK) { conn_close(c, 0); return; }
  if (c->any_allowed) send_answer(c, 3, 0, 0, NULL, (DWORD)c->last_err);
  else send_answer(c, 2, 0, 0, NULL, 0);
}

// The owner's page has just got a local address in place of another. Its connections to local addresses that
// the rule refuses from now on end here, before the new one is made. Of one that is still connecting, every local
// attempt that runs is asked for: a public one beside it doesn't save it. They are freed later, because the caller
// may be going through the list.
static void end_refused(br_conn *by) {
  br_conn *c;
  int i;
  for (c = by->r->head; c; c = c->next) {
    struct sockaddr_storage to;
    int len = (int)sizeof to, ok = 1;
    if (c == by || c->owner != by->owner || c->closing || !c->local_flag || !c->rule) continue;
    if (c->s[1] != INVALID_SOCKET)
      ok = getpeername(c->s[1], (struct sockaddr *)&to, &len) == 0 && c->rule(c->ctx, c->owner, c->name, c->port, (struct sockaddr *)&to);
    for (i = 0; i < 16 && ok; i++)
      if (c->trys[i] != INVALID_SOCKET && c->try_local[i])
        ok = c->rule(c->ctx, c->owner, c->name, c->port, (struct sockaddr *)&c->addr[i]);
    if (!ok) conn_close(c, 0);
  }
  br_end(by->r, by->owner, 2);
}

static void start_next_attempt(br_conn *c) {
  DWORD now = GetTickCount();
  if (c->closing || c->state != ST_CONNECTING) return;
  while (c->next_idx < c->naddr) {
    int idx = c->next_idx++;
    struct sockaddr_storage sa = c->addr[idx];
    SOCKET s;
    int res, one = 1;
    struct sockaddr_storage any;
    if (sa.ss_family != AF_INET && sa.ss_family != AF_INET6) continue;
    set_port(&sa, c->port);
    c->addr[idx] = sa;
    res = c->rule ? c->rule(c->ctx, c->owner, c->name, c->port, (struct sockaddr *)&sa) : 1;
    if (res == 0) continue;
    if (res == 3) { end_refused(c); res = 2; }
    c->any_allowed = 1;
    if (res == 2) c->local_flag = 1; // until one wins: br_end must also end it while a local attempt runs
    c->try_local[idx] = (res == 2);
    if (!g_connectex) { c->last_err = WSAEINVAL; continue; }
    s = WSASocketW(sa.ss_family, SOCK_STREAM, IPPROTO_TCP, NULL, 0,
                   WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) { c->last_err = WSAGetLastError(); continue; }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof one);
    memset(&any, 0, sizeof any);
    any.ss_family = sa.ss_family;
    if (bind(s, (struct sockaddr *)&any, salen(&sa)) == SOCKET_ERROR) {
      c->last_err = WSAGetLastError();
      closesocket(s);
      continue;
    }
    if (!CreateIoCompletionPort((HANDLE)s, c->r->port, (ULONG_PTR)c, 0)) {
      c->last_err = GetLastError();
      closesocket(s);
      continue;
    }
    c->trys[idx] = s;
    c->con[idx].kind = OP_CONNECT;
    c->con[idx].c = c;
    c->con[idx].idx = idx;
    c->con[idx].dir = -1;
    c->cpending++;
    c->pending++;
    c->next_start = now + (DWORD)br_next_ms;
    if (!g_connectex(s, (struct sockaddr *)&sa, salen(&sa), NULL, 0, NULL, &c->con[idx].ov)) {
      int e = WSAGetLastError();
      if (e != WSA_IO_PENDING) {
        c->pending--;
        c->cpending--;
        c->last_err = e;
        if (c->trys[idx] != INVALID_SOCKET) { closesocket(c->trys[idx]); c->trys[idx] = INVALID_SOCKET; }
        c->next_start = now;
        continue;
      }
    }
    return;
  }
  if (c->cpending == 0 && !c->got_success) finish_connect_fail(c);
}

static void begin_connect(br_conn *c) {
  c->state = ST_CONNECTING;
  c->next_idx = 0;
  c->any_allowed = 0;
  c->last_err = 0;
  c->cpending = 0;
  c->got_success = 0;
  c->next_start = GetTickCount();
  order_addrs(c);
  start_next_attempt(c);
}

static int count_lookups(br_conn *c) {
  int n = 0;
  br_conn *x;
  for (x = c->r->head; x; x = x->next)
    if (x != c && x->owner == c->owner && x->state == ST_LOOKUP && !x->closing) n++;
  return n;
}

static void start_real_lookup(br_conn *c) {
  ADDRINFOEXW hints;
  int rc;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  if (MultiByteToWideChar(CP_UTF8, 0, c->name, -1, c->wname, 254) == 0) {
    send_answer(c, 1, 0, 0, NULL, 0);
    return;
  }
  c->dns_result = NULL;
  c->dns_handle = NULL;
  c->lookup_pending = 1;
  c->dns.kind = OP_DNS;
  c->dns.c = c;
  c->dns.dir = -1;
  c->pending++;
  rc = GetAddrInfoExW(c->wname, NULL, NS_DNS, NULL, &hints, &c->dns_result, NULL,
                      &c->dns.ov, dns_done, &c->dns_handle);
  if (rc != WSA_IO_PENDING) dns_done((DWORD)rc, 0, &c->dns.ov); // the routine isn't called for an answer at once
}

static void start_lookup(br_conn *c) {
  struct in_addr in4;
  struct in6_addr in6;
  memset(&in4, 0, sizeof in4);
  memset(&in6, 0, sizeof in6);
  if (is_localhost_name(c->name)) {
    struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&c->addr[0];
    struct sockaddr_in *s4 = (struct sockaddr_in *)&c->addr[1];
    memset(&c->addr[0], 0, sizeof(c->addr[0]));
    memset(&c->addr[1], 0, sizeof(c->addr[1]));
    s6->sin6_family = AF_INET6;
    s6->sin6_addr = in6addr_loopback;
    s4->sin_family = AF_INET;
    s4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    c->naddr = 2;
    begin_connect(c);
    return;
  }
  if (InetPtonA(AF_INET, c->name, &in4) == 1) {
    struct sockaddr_in *s4 = (struct sockaddr_in *)&c->addr[0];
    memset(&c->addr[0], 0, sizeof(c->addr[0]));
    s4->sin_family = AF_INET;
    s4->sin_addr = in4;
    c->naddr = 1;
    begin_connect(c);
    return;
  }
  if (InetPtonA(AF_INET6, c->name, &in6) == 1) {
    struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&c->addr[0];
    memset(&c->addr[0], 0, sizeof(c->addr[0]));
    s6->sin6_family = AF_INET6;
    s6->sin6_addr = in6;
    c->naddr = 1;
    begin_connect(c);
    return;
  }
  if (is_weird_name(c->name)) { send_answer(c, 1, 0, 0, NULL, 0); return; }
  if (count_lookups(c) >= 32) { send_answer(c, 5, 0, 0, NULL, 0); return; }
  c->state = ST_LOOKUP;
  c->lookup_timedout = 0;
  c->lookup_sim = 0;
  c->lookup_due = GetTickCount() + (DWORD)br_lookup_ms;
  if (br_test_lookup) {
    int n = br_test_lookup(c->name, c->addr, 16);
    if (n == -2) { c->lookup_sim = 1; return; }
    if (n == -1) { start_real_lookup(c); return; }
    if (n <= 0) { send_answer(c, 1, 0, 0, NULL, 0); return; }
    c->naddr = n > 16 ? 16 : n;
    begin_connect(c);
    return;
  }
  start_real_lookup(c);
}

static void start_open(br_conn *c) {
  if (c->owner_counted && br_owned(c->r, c->owner) > 256) {
    send_answer(c, 5, 0, 0, NULL, 0);
    return;
  }
  start_lookup(c);
}

static void start_link_conn(br_conn *c) {
  struct sockaddr_in *s4;
  if (c->owner_counted && br_owned(c->r, c->owner) > 256) {
    conn_close(c, 0);
    return;
  }
  s4 = (struct sockaddr_in *)&c->addr[0];
  memset(&c->addr[0], 0, sizeof(c->addr[0]));
  s4->sin_family = AF_INET;
  s4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  c->naddr = 1;
  begin_connect(c);
}

static void handle_dns(br_conn *c, DWORD err) {
  PADDRINFOEXW ai;
  c->lookup_pending = 0;
  if (c->closing || c->lookup_timedout || c->state != ST_LOOKUP) {
    if (c->dns_result) { FreeAddrInfoExW(c->dns_result); c->dns_result = NULL; }
    return;
  }
  if (err != 0 || !c->dns_result) {
    if (c->dns_result) { FreeAddrInfoExW(c->dns_result); c->dns_result = NULL; }
    send_answer(c, 1, 0, 0, NULL, err);
    return;
  }
  c->naddr = 0;
  for (ai = c->dns_result; ai && c->naddr < 16; ai = ai->ai_next) {
    if (ai->ai_addr && (ai->ai_family == AF_INET || ai->ai_family == AF_INET6)) {
      int alen = (int)ai->ai_addrlen;
      if (alen > (int)sizeof(c->addr[c->naddr])) alen = (int)sizeof(c->addr[c->naddr]);
      memset(&c->addr[c->naddr], 0, sizeof(c->addr[c->naddr]));
      memcpy(&c->addr[c->naddr], ai->ai_addr, (size_t)alen);
      c->naddr++;
    }
  }
  FreeAddrInfoExW(c->dns_result);
  c->dns_result = NULL;
  if (c->naddr == 0) send_answer(c, 1, 0, 0, NULL, 0);
  else begin_connect(c);
}

// Both ends have the same address: what was taken for a public address is this PC.
static int is_self(SOCKET s, const struct sockaddr_storage *to) {
  struct sockaddr_storage own;
  int len = (int)sizeof own;
  memset(&own, 0, sizeof own);
  if (getsockname(s, (struct sockaddr *)&own, &len) != 0 || own.ss_family != to->ss_family) return 1;
  if (own.ss_family == AF_INET)
    return memcmp(&((struct sockaddr_in *)&own)->sin_addr, &((const struct sockaddr_in *)to)->sin_addr, 4) == 0;
  return memcmp(&((struct sockaddr_in6 *)&own)->sin6_addr, &((const struct sockaddr_in6 *)to)->sin6_addr, 16) == 0;
}

static void handle_connect(br_relay *r, br_conn *c, br_op *op, BOOL ok) {
  int idx = op->idx;
  c->pending--;
  c->cpending--;
  if (c->closing) {
    if (c->trys[idx] != INVALID_SOCKET) { closesocket(c->trys[idx]); c->trys[idx] = INVALID_SOCKET; }
    maybe_free(r, c);
    return;
  }
  if (c->got_success || c->state != ST_CONNECTING) {
    if (c->trys[idx] != INVALID_SOCKET) { closesocket(c->trys[idx]); c->trys[idx] = INVALID_SOCKET; }
    maybe_free(r, c);
    return;
  }
  if (ok && c->trys[idx] != INVALID_SOCKET) {
    setsockopt(c->trys[idx], SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
    if (br_check_self && c->mode != MODE_LINK && !c->try_local[idx] && is_self(c->trys[idx], &c->addr[idx])) {
      closesocket(c->trys[idx]);
      c->trys[idx] = INVALID_SOCKET;
    }
  }
  if (ok) {
    SOCKET s = c->trys[idx];
    c->trys[idx] = INVALID_SOCKET;
    if (s == INVALID_SOCKET) {
      c->last_err = WSAECONNABORTED;
      c->next_start = GetTickCount();
      start_next_attempt(c);
    } else {
      int i, fam;
      c->got_success = 1;
      c->local_flag = c->try_local[idx];
      for (i = 0; i < 16; i++)
        if (i != idx && c->trys[i] != INVALID_SOCKET) { closesocket(c->trys[i]); c->trys[i] = INVALID_SOCKET; }
      c->s[1] = s;
      if (c->mode == MODE_LINK) start_copy(c);
      else {
        fam = c->addr[idx].ss_family == AF_INET ? 4 : 6;
        send_answer(c, 0, fam, c->port, (struct sockaddr *)&c->addr[idx], 0);
      }
    }
  } else {
    int e = WSAGetLastError();
    if (c->trys[idx] != INVALID_SOCKET) { closesocket(c->trys[idx]); c->trys[idx] = INVALID_SOCKET; }
    c->last_err = e;
    c->next_start = GetTickCount();
    start_next_attempt(c);
  }
  maybe_free(r, c);
}

static void handle_answer(br_relay *r, br_conn *c, BOOL ok) {
  c->pending--;
  if (c->closing) { maybe_free(r, c); return; }
  if (!ok) { conn_close(c, 0); maybe_free(r, c); return; }
  if (c->answer_status == 0) {
    if (c->s[1] != INVALID_SOCKET) start_copy(c);
  } else {
    if (c->s[0] != INVALID_SOCKET) {
      shutdown(c->s[0], SD_SEND);
      closesocket(c->s[0]);
      c->s[0] = INVALID_SOCKET;
    }
    conn_close(c, 0);
  }
  maybe_free(r, c);
}

static VOID CALLBACK dns_done(DWORD err, DWORD bytes, LPWSAOVERLAPPED ov) {
  br_op *op = CONTAINING_RECORD((OVERLAPPED *)ov, br_op, ov);
  br_conn *c = op->c;
  (void)bytes;
  PostQueuedCompletionStatus(c->r->port, err, (ULONG_PTR)c, (OVERLAPPED *)ov);
}

static void timeout_lookup(br_conn *c) {
  if (c->closing) return;
  if (c->lookup_pending && c->dns_handle) {
    if (g_cancel) g_cancel(&c->dns_handle);
    c->dns_handle = NULL;
  }
  c->lookup_timedout = 1;
  send_answer(c, 4, 0, 0, NULL, 0);
}

static void add_wait(DWORD *best, DWORD due, DWORD now) {
  DWORD d;
  if (*best == 0) return;
  d = due - now;
  if ((INT)d <= 0) *best = 0;
  else if (d < *best) *best = d;
}

static DWORD next_wait(br_relay *r) {
  DWORD now = GetTickCount(), best = INFINITE;
  br_conn *c;
  for (c = r->head; c; c = c->next) {
    if (c->closing) continue;
    if (c->state == ST_LOOKUP) {
      add_wait(&best, c->total_due, now);
      add_wait(&best, c->lookup_due, now);
    } else if (c->state == ST_CONNECTING) {
      add_wait(&best, c->total_due, now);
      if (c->next_idx < c->naddr) add_wait(&best, c->next_start, now);
    }
  }
  return best;
}

static void process_timers(br_relay *r) {
  DWORD now = GetTickCount();
  br_conn *c = r->head;
  while (c) {
    br_conn *nx = c->next;
    if (!c->closing) {
      if (c->state == ST_LOOKUP) {
        if ((INT)(now - c->total_due) >= 0) timeout_lookup(c);
        else if ((INT)(now - c->lookup_due) >= 0) timeout_lookup(c);
      } else if (c->state == ST_CONNECTING) {
        if ((INT)(now - c->total_due) >= 0) {
          if (c->mode == MODE_LINK) conn_close(c, 0);
          else send_answer(c, 4, 0, 0, NULL, 0);
        }
        else if (c->next_idx < c->naddr && (INT)(now - c->next_start) >= 0) start_next_attempt(c);
      }
    }
    maybe_free(r, c);
    c = nx;
  }
}

static void close_all(br_relay *r) {
  br_conn *c = r->head;
  while (c) {
    br_conn *nx = c->next;
    conn_close(c, 0);
    maybe_free(r, c);
    c = nx;
  }
}

static DWORD WINAPI relay_thread(LPVOID arg) {
  br_relay *r = (br_relay *)arg;
  for (;;) {
    DWORD bytes = 0, wait;
    ULONG_PTR key = 0;
    OVERLAPPED *ov = NULL;
    BOOL ok;
    wait = r->stopping ? INFINITE : next_wait(r);
    ok = GetQueuedCompletionStatus(r->port, &bytes, &key, &ov, wait);
    if (key == STOP_KEY && ov == NULL) {
      r->stopping = 1;
      close_all(r);
      if (!r->head) break;
      continue;
    }
    if (key == MSG_KEY && ov != NULL) {
      br_msg *m = CONTAINING_RECORD(ov, br_msg, ov);
      br_conn *c = r->head;
      while (c) {
        br_conn *nx = c->next;
        if (c->owner == m->owner && (!m->only_local || c->local_flag)) {
          if (m->only_local != 2) conn_close(c, 0);
          maybe_free(r, c);
        }
        c = nx;
      }
      free(m);
      continue;
    }
    if (ov == NULL) {
      if (!ok && GetLastError() == WAIT_TIMEOUT) { process_timers(r); continue; }
      if (!ok) break;
      continue;
    }
    {
      br_op *op = CONTAINING_RECORD(ov, br_op, ov);
      br_conn *c = op->c;
      if (op->kind == OP_ADD) {
        c->prev = NULL;
        c->next = r->head;
        if (r->head) r->head->prev = c;
        r->head = c;
        if (r->stopping) conn_close(c, 0);
        else if (c->mode == MODE_RAW) start_copy(c);
        else if (c->mode == MODE_LINK) start_link_conn(c);
        else start_open(c);
        maybe_free(r, c);
      } else if (op->kind == OP_DNS) {
        c->pending--;
        handle_dns(c, (DWORD)bytes);
        maybe_free(r, c);
      } else if (op->kind == OP_CONNECT) {
        handle_connect(r, c, op, ok);
      } else if (op->kind == OP_ANSWER) {
        handle_answer(r, c, ok);
      } else {
        int dir = op->dir;
        c->pending--;
        if (c->closing) {
        } else if (!ok) {
          conn_fail(c);
        } else if (op->kind == OP_WAIT) {
          start_recv(c, dir, 1);
        } else if (op->kind == OP_RECV) {
          if (bytes == 0) {
            shutdown(c->s[dir ^ 1], SD_SEND);
            c->done[dir] = 1;
            if (c->done[0] && c->done[1]) conn_close(c, 0);
          } else {
            c->len[dir] = (int)bytes;
            c->off[dir] = 0;
            start_send(c, dir, 0, (int)bytes);
          }
        } else {
          if (bytes == 0) conn_fail(c);
          else {
            c->off[dir] += (int)bytes;
            if (c->off[dir] < c->len[dir])
              start_send(c, dir, c->off[dir], c->len[dir] - c->off[dir]);
            else
              start_recv(c, dir, 0);
          }
        }
        maybe_free(r, c);
      }
    }
    if (!r->stopping) process_timers(r);
    if (r->stopping && r->head == NULL) break;
  }
  return 0;
}

static void copy_name(char *dst, const char *src) {
  size_t n = src ? strlen(src) : 0;
  if (n > 253) n = 253;
  if (n) memcpy(dst, src, n);
  dst[n] = 0;
}

br_relay *br_start(void) {
  br_relay *r = (br_relay *)calloc(1, sizeof(*r));
  SOCKET s;
  if (!r) return NULL;
  InitializeCriticalSection(&r->lock);
  r->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
  if (!r->port) { DeleteCriticalSection(&r->lock); free(r); return NULL; }
  g_cancel = (INT (WSAAPI *)(LPHANDLE))(void *)GetProcAddress(GetModuleHandleW(L"ws2_32.dll"), "GetAddrInfoExCancel");
  s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
  if (s != INVALID_SOCKET) {
    GUID g = WSAID_CONNECTEX;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, (DWORD)sizeof g,
             &g_connectex, (DWORD)sizeof g_connectex, &bytes, NULL, NULL);
    closesocket(s);
  }
  r->thread = CreateThread(NULL, (SIZE_T)128 * 1024, relay_thread, r,
                           STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (!r->thread) { CloseHandle(r->port); DeleteCriticalSection(&r->lock); free(r); return NULL; }
  return r;
}

int br_add(br_relay *r, SOCKET a, SOCKET b) {
  br_conn *c;
  if (!r) { closesocket(a); closesocket(b); return 0; }
  c = (br_conn *)calloc(1, sizeof(*c));
  if (!c) { closesocket(a); closesocket(b); return 0; }
  c->r = r;
  c->s[0] = a; c->s[1] = b;
  c->mode = MODE_RAW;
  c->state = ST_NEW;
  init_trys(c);
  c->add.kind = OP_ADD; c->add.c = c; c->add.dir = -1;
  InterlockedIncrement(&r->count);
  if (!CreateIoCompletionPort((HANDLE)a, r->port, (ULONG_PTR)c, 0) ||
      !CreateIoCompletionPort((HANDLE)b, r->port, (ULONG_PTR)c, 0)) {
    closesocket(a); closesocket(b); free(c);
    InterlockedDecrement(&r->count); return 0;
  }
  if (!PostQueuedCompletionStatus(r->port, 0, (ULONG_PTR)c, &c->add.ov)) {
    closesocket(a); closesocket(b); free(c);
    InterlockedDecrement(&r->count); return 0;
  }
  return 1;
}

int br_open(br_relay *r, unsigned owner, SOCKET pair, const char *name, int port,
            br_rule rule, void *ctx) {
  br_conn *c;
  if (!r || pair == INVALID_SOCKET) { if (pair != INVALID_SOCKET) closesocket(pair); return 0; }
  c = (br_conn *)calloc(1, sizeof(*c));
  if (!c) { closesocket(pair); return 0; }
  c->r = r;
  c->s[0] = pair; c->s[1] = INVALID_SOCKET;
  c->mode = MODE_OPEN;
  c->state = ST_NEW;
  c->owner = owner;
  c->rule = rule;
  c->ctx = ctx;
  c->port = port;
  copy_name(c->name, name ? name : "");
  c->created = GetTickCount();
  c->total_due = c->created + (DWORD)br_total_ms;
  init_trys(c);
  c->add.kind = OP_ADD; c->add.c = c; c->add.dir = -1;
  if (!inc_owner(r, owner)) { closesocket(pair); free(c); return 0; }
  c->owner_counted = 1;
  InterlockedIncrement(&r->count);
  if (!CreateIoCompletionPort((HANDLE)pair, r->port, (ULONG_PTR)c, 0)) {
    closesocket(pair); dec_owner(r, owner); InterlockedDecrement(&r->count); free(c); return 0;
  }
  if (!PostQueuedCompletionStatus(r->port, 0, (ULONG_PTR)c, &c->add.ov)) {
    closesocket(pair); dec_owner(r, owner); InterlockedDecrement(&r->count); free(c); return 0;
  }
  return 1;
}

int br_link(br_relay *r, unsigned owner, SOCKET pair, int port) {
  br_conn *c;
  if (!r || pair == INVALID_SOCKET) { if (pair != INVALID_SOCKET) closesocket(pair); return 0; }
  c = (br_conn *)calloc(1, sizeof(*c));
  if (!c) { closesocket(pair); return 0; }
  c->r = r;
  c->s[0] = pair; c->s[1] = INVALID_SOCKET;
  c->mode = MODE_LINK;
  c->state = ST_NEW;
  c->owner = owner;
  c->port = port;
  c->created = GetTickCount();
  c->total_due = c->created + (DWORD)br_total_ms;
  init_trys(c);
  c->add.kind = OP_ADD; c->add.c = c; c->add.dir = -1;
  if (!inc_owner(r, owner)) { closesocket(pair); free(c); return 0; }
  c->owner_counted = 1;
  InterlockedIncrement(&r->count);
  if (!CreateIoCompletionPort((HANDLE)pair, r->port, (ULONG_PTR)c, 0)) {
    closesocket(pair); dec_owner(r, owner); InterlockedDecrement(&r->count); free(c); return 0;
  }
  if (!PostQueuedCompletionStatus(r->port, 0, (ULONG_PTR)c, &c->add.ov)) {
    closesocket(pair); dec_owner(r, owner); InterlockedDecrement(&r->count); free(c); return 0;
  }
  return 1;
}

void br_end(br_relay *r, unsigned owner, int only_local) {
  br_msg *m;
  if (!r) return;
  m = (br_msg *)calloc(1, sizeof(*m));
  if (!m) return;
  m->owner = owner;
  m->only_local = only_local;
  if (!PostQueuedCompletionStatus(r->port, 0, MSG_KEY, &m->ov)) free(m);
}

int br_count(br_relay *r) {
  if (!r) return 0;
  return (int)InterlockedCompareExchange(&r->count, 0, 0);
}

void br_stop(br_relay *r) {
  if (!r) return;
  PostQueuedCompletionStatus(r->port, 0, STOP_KEY, NULL);
  WaitForSingleObject(r->thread, INFINITE);
  CloseHandle(r->thread);
  CloseHandle(r->port);
  DeleteCriticalSection(&r->lock);
  free(r->own);
  free(r);
}
