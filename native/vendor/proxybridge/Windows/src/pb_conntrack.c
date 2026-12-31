#include "pb_internal.h"

DWORD get_tracked_tcp_pid(UINT16 src_port, BOOL is_ipv6)
{
    PROCESS_IDENTITY owner = {0}, current = {0};
    AcquireSRWLockShared(&lock);
    for (CONNECTION_INFO *c = connection_hash_table[src_port % CONNECTION_HASH_SIZE]; c; c = c->next)
        if (c->src_port == src_port && !c->is_udp && c->is_ipv6 == is_ipv6) { owner = c->owner; break; }
    ReleaseSRWLockShared(&lock);
    return get_process_identity(owner.pid, &current) && current.created == owner.created ? owner.pid : 0;
}

// Connection tracking: forward table, reverse index, logged connections.
BOOL connection_owner_matches(const CONNECTION_INFO *connection)
{
    return !connection->is_udp || udp_owner_matches(connection->is_ipv6,
        connection->is_ipv6 ? (const void *)connection->src_ip6 : &connection->src_ip,
        connection->src_port, &connection->owner);
}

// Reverse-index helpers. Keyed by the ORIGINAL destination (what the app connected to) -
// an inbound relay reply carries that as its source. All callers hold `lock` exclusively.
UINT32 rev_hash_v4(UINT32 dest_ip, UINT16 dest_port)
{
    UINT32 h = dest_ip * 2654435761u ^ ((UINT32)dest_port * 40503u);
    return h % CONNECTION_HASH_SIZE;
}

UINT32 rev_hash_v6(const UINT8 dest_ip6[16], UINT16 dest_port)
{
    UINT32 h = (UINT32)dest_port * 40503u;
    for (int i = 0; i < 16; i++) h = h * 31u + dest_ip6[i];
    return h % CONNECTION_HASH_SIZE;
}

// Datagrams can queue before the relay consumes them. Carry a flow-specific
// port on the local hop so later packets cannot change a queued packet's peer.
static CONNECTION_INFO *udp_relays[65536];
static UINT16 next_relay_port = 1024;

static UINT16 reserve_udp_port(void)
{
    for (unsigned i = 1024; i <= 65535; ++i) {
        UINT16 port = next_relay_port++;
        if (!next_relay_port) next_relay_port = 1024;
        if (port != LOCAL_UDP_RELAY_PORT && !udp_relays[port]) return port;
    }
    return 0;
}

static CONNECTION_INFO **find_flow(UINT16 sp, BOOL udp, BOOL v6, const void *src, const void *dest, UINT16 dp)
{
    CONNECTION_INFO **slot = &connection_hash_table[sp % CONNECTION_HASH_SIZE];
    while (*slot) {
        CONNECTION_INFO *c = *slot;
        if (c->src_port == sp && c->is_udp == udp && c->is_ipv6 == v6 &&
            (!udp || (c->orig_dest_port == dp &&
             memcmp(v6 ? (const void *)c->src_ip6 : &c->src_ip, src, v6 ? 16 : 4) == 0 &&
             memcmp(v6 ? (const void *)c->orig_dest_ip6 : &c->orig_dest_ip, dest, v6 ? 16 : 4) == 0))) break;
        slot = &c->next;
    }
    return slot;
}

void rev_insert(CONNECTION_INFO *c)
{
    UINT32 b = c->is_ipv6 ? rev_hash_v6(c->orig_dest_ip6, c->orig_dest_port)
                          : rev_hash_v4(c->orig_dest_ip, c->orig_dest_port);
    c->rev_bucket = b;
    c->rev_next = connection_rev_table[b];
    connection_rev_table[b] = c;
    c->in_rev = TRUE;
}

void rev_unlink(CONNECTION_INFO *c)
{
    if (c->relay_port) udp_relays[c->relay_port] = NULL;
    if (!c->in_rev) return;
    CONNECTION_INFO **pp = &connection_rev_table[c->rev_bucket];
    while (*pp) { if (*pp == c) { *pp = c->rev_next; break; } pp = &(*pp)->rev_next; }
    c->in_rev = FALSE;
    c->rev_next = NULL;
}

static UINT16 track_connection(UINT16 sp, BOOL udp, BOOL v6, const void *src, const void *dest,
                               UINT16 dp, UINT32 proxy_id, const PROCESS_IDENTITY *owner)
{
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **slot = find_flow(sp, udp, v6, src, dest, dp);
    CONNECTION_INFO *c = *slot;
    if (c) rev_unlink(c);
    else c = calloc(1, sizeof(*c));
    if (!c || (udp && !(c->relay_port = reserve_udp_port()))) {
        if (c) {
            *slot = c->next;
            free(c);
        }
        ReleaseSRWLockExclusive(&lock);
        return 0;
    }
    c->src_port = sp;
    c->is_udp = udp;
    c->is_ipv6 = v6;
    memcpy(v6 ? (void *)c->src_ip6 : &c->src_ip, src, v6 ? 16 : 4);
    memcpy(v6 ? (void *)c->orig_dest_ip6 : &c->orig_dest_ip, dest, v6 ? 16 : 4);
    c->orig_dest_port = dp;
    c->proxy_config_id = proxy_id;
    if (owner) c->owner = *owner;
    c->is_tracked = TRUE;
    c->fin_flags = 0;
    c->last_activity = GetTickCount64();
    *slot = c;
    rev_insert(c);
    if (udp) udp_relays[c->relay_port] = c;
    UINT16 port = udp ? c->relay_port : sp;
    ReleaseSRWLockExclusive(&lock);
    return port;
}

UINT16 add_connection(UINT16 sp, BOOL udp, UINT32 src, UINT32 dest, UINT16 dp, UINT32 proxy_id, const PROCESS_IDENTITY *owner)
{
    return track_connection(sp, udp, FALSE, &src, &dest, dp, proxy_id, owner);
}

UINT16 add_connection_v6(UINT16 sp, BOOL udp, const UINT8 src[16], const UINT8 dest[16], UINT16 dp, UINT32 proxy_id, const PROCESS_IDENTITY *owner)
{
    return track_connection(sp, udp, TRUE, src, dest, dp, proxy_id, owner);
}

BOOL get_connection_full_v6(UINT16 src_port, BOOL is_udp, UINT8 dest_ip6[16], UINT16 *dest_port, UINT32 *proxy_config_id)
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);
    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];
    while (conn != NULL) {
        if (conn->src_port == src_port && conn->is_udp == is_udp && conn->is_ipv6 && connection_owner_matches(conn)) {
            memcpy(dest_ip6, conn->orig_dest_ip6, 16);
            *dest_port = conn->orig_dest_port;
            if (proxy_config_id != NULL) *proxy_config_id = conn->proxy_config_id;
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);
    return found;
}

BOOL udp_relay_lookup(UINT16 relay_port, BOOL v6, const void *local, void *remote, UINT16 *remote_port,
                      UINT16 *client_port, UINT32 *proxy_id)
{
    AcquireSRWLockShared(&lock);
    CONNECTION_INFO *c = udp_relays[relay_port];
    BOOL valid = c && c->is_ipv6 == v6 &&
        (!local || memcmp(v6 ? (const void *)c->src_ip6 : &c->src_ip, local, v6 ? 16 : 4) == 0) &&
        connection_owner_matches(c);
    if (valid) {
        memcpy(remote, v6 ? (const void *)c->orig_dest_ip6 : &c->orig_dest_ip, v6 ? 16 : 4);
        *remote_port = c->orig_dest_port;
        if (client_port) *client_port = c->src_port;
        if (proxy_id) *proxy_id = c->proxy_config_id;
    }
    ReleaseSRWLockShared(&lock);
    return valid;
}

BOOL find_udp_sender(BOOL v6, const void *remote, UINT16 remote_port, UINT32 proxy_id, void *local, UINT16 *relay_port)
{
    UINT32 bucket = v6 ? rev_hash_v6(remote, remote_port) : rev_hash_v4(*(const UINT32 *)remote, remote_port);
    AcquireSRWLockShared(&lock);
    CONNECTION_INFO *best = NULL;
    for (CONNECTION_INFO *c = connection_rev_table[bucket]; c; c = c->rev_next) {
        if (c->is_udp && c->is_ipv6 == v6 && c->proxy_config_id == proxy_id &&
            c->orig_dest_port == remote_port &&
            memcmp(v6 ? (const void *)c->orig_dest_ip6 : &c->orig_dest_ip, remote, v6 ? 16 : 4) == 0 &&
            (!best || c->last_activity > best->last_activity) && connection_owner_matches(c))
            best = c;
    }
    if (best) {
        memcpy(local, v6 ? (const void *)best->src_ip6 : &best->src_ip, v6 ? 16 : 4);
        *relay_port = best->relay_port;
        InterlockedExchange64((LONGLONG volatile *)&best->last_activity, (LONGLONG)GetTickCount64());
    }
    ReleaseSRWLockShared(&lock);
    return best != NULL;
}

UINT16 udp_flow_validate(UINT16 src_port, BOOL is_ipv6, const void *src_ip, const void *dest_ip, UINT16 dest_port)
{
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **pp = find_flow(src_port, TRUE, is_ipv6, src_ip, dest_ip, dest_port);
    CONNECTION_INFO *c = *pp;
    UINT16 port = 0;
    if (c) {
        if ((now > c->last_activity && now - c->last_activity > UDP_REEVAL_IDLE_MS) || !connection_owner_matches(c)) {
            *pp = c->next;
            rev_unlink(c);
            free(c);
        } else {
            c->last_activity = now;
            port = c->relay_port;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return port;
}

#define UDP_DIRECT_SLOTS 4096
typedef struct {
    UINT8 src[16], dst[16];
    UINT16 sp, dp;
    BOOL v6;
    DWORD until;
    PROCESS_IDENTITY owner;
    ULONGLONG checked_batch;
} UDP_DIRECT_ENTRY;
static UDP_DIRECT_ENTRY g_udp_direct[2][UDP_DIRECT_SLOTS];

static UDP_DIRECT_ENTRY *udp_direct_slot(BOOL local_udp, BOOL v6, const void *dst, UINT16 sp, UINT16 dp, UINT8 key[16])
{
    memset(key, 0, 16);
    memcpy(key, dst, v6 ? 16 : 4);
    UINT32 h = ((UINT32)sp << 16) ^ dp ^ (v6 ? 0x9E3779B9u : 0);
    for (int i = 0; i < 16; i++) h = h * 31u + key[i];
    return &g_udp_direct[local_udp != FALSE][h % UDP_DIRECT_SLOTS];
}

BOOL udp_direct_cached(BOOL local_udp, BOOL is_ipv6, const void *src, const void *dst, UINT16 src_port, UINT16 dst_port, ULONGLONG batch)
{
    UINT8 key[16];
    UDP_DIRECT_ENTRY *e = udp_direct_slot(local_udp, is_ipv6, dst, src_port, dst_port, key);
    if (!e->until || e->sp != src_port || e->dp != dst_port || e->v6 != is_ipv6 ||
        memcmp(e->dst, key, 16) || memcmp(e->src, src, is_ipv6 ? 16 : 4) ||
        (int)(e->until - GetTickCount()) <= 0) return FALSE;
    // The entire batch was received before the first ownership check. Never
    // carry that check across reads, even if the port and addresses are reused.
    if (batch == 0 || e->checked_batch != batch) {
        if (!udp_owner_matches(is_ipv6, src, src_port, &e->owner)) return FALSE;
        e->checked_batch = batch;
    }
    return TRUE;
}

void udp_direct_remember(BOOL local_udp, BOOL is_ipv6, const void *src, const void *dst, UINT16 src_port, UINT16 dst_port, const PROCESS_IDENTITY *owner)
{
    UINT8 key[16];
    UDP_DIRECT_ENTRY *e = udp_direct_slot(local_udp, is_ipv6, dst, src_port, dst_port, key);
    memcpy(e->dst, key, 16); e->sp = src_port; e->dp = dst_port; e->v6 = is_ipv6;
    memcpy(e->src, src, is_ipv6 ? 16 : 4); e->owner = *owner;
    e->checked_batch = 0;
    DWORD u = GetTickCount() + UDP_DIRECT_TTL_MS;
    e->until = u ? u : 1;
}

void udp_direct_reset(void)
{
    memset(g_udp_direct, 0, sizeof(g_udp_direct));
}

BOOL is_connection_tracked(UINT16 src_port, BOOL is_udp, BOOL is_ipv6)
{
    BOOL tracked = FALSE;
    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL) {
        if (conn->src_port == src_port && conn->is_udp == is_udp && conn->is_ipv6 == is_ipv6 && conn->is_tracked && connection_owner_matches(conn)) {
            tracked = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);
    return tracked;
}

BOOL get_connection(UINT16 src_port, BOOL is_udp, UINT32 *dest_ip, UINT16 *dest_port)
{
    BOOL found = FALSE;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6 && connection_owner_matches(conn))
        {
            *dest_ip = conn->orig_dest_ip;
            *dest_port = conn->orig_dest_port;
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return found;
}

BOOL get_connection_full(UINT16 src_port, BOOL is_udp, UINT32 *dest_ip, UINT16 *dest_port, UINT32 *proxy_config_id)
{
    BOOL found = FALSE;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6 && connection_owner_matches(conn))
        {
            *dest_ip = conn->orig_dest_ip;
            *dest_port = conn->orig_dest_port;
            if (proxy_config_id != NULL) *proxy_config_id = conn->proxy_config_id;
            InterlockedExchange64((LONGLONG volatile*)&conn->last_activity, (LONGLONG)GetTickCount64());
            found = TRUE;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return found;
}

UINT32 get_connection_proxy_id(UINT16 src_port, BOOL is_udp)
{
    UINT32 proxy_config_id = 0;

    AcquireSRWLockShared(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO *conn = connection_hash_table[hash];

    while (conn != NULL)
    {
        if (conn->src_port == src_port && conn->is_udp == is_udp && !conn->is_ipv6 && connection_owner_matches(conn))
        {
            proxy_config_id = conn->proxy_config_id;
            break;
        }
        conn = conn->next;
    }
    ReleaseSRWLockShared(&lock);

    return proxy_config_id;
}

void remove_connection(UINT16 src_port, BOOL is_udp, BOOL is_ipv6)
{
    AcquireSRWLockExclusive(&lock);

    int hash = src_port % CONNECTION_HASH_SIZE;
    CONNECTION_INFO **conn_ptr = &connection_hash_table[hash];

    while (*conn_ptr != NULL)
    {
        if ((*conn_ptr)->src_port == src_port && (*conn_ptr)->is_udp == is_udp && (*conn_ptr)->is_ipv6 == is_ipv6)
        {
            CONNECTION_INFO *to_free = *conn_ptr;
            *conn_ptr = (*conn_ptr)->next;
            rev_unlink(to_free);
            free(to_free);
            break;
        }
        conn_ptr = &(*conn_ptr)->next;
    }
    ReleaseSRWLockExclusive(&lock);
}

void connection_fin(UINT16 src_port, BOOL is_ipv6, UINT8 bit)
{
    AcquireSRWLockExclusive(&lock);
    CONNECTION_INFO **pp = &connection_hash_table[src_port % CONNECTION_HASH_SIZE];
    while (*pp != NULL && !((*pp)->src_port == src_port && !(*pp)->is_udp && (*pp)->is_ipv6 == is_ipv6))
        pp = &(*pp)->next;
    CONNECTION_INFO *c = *pp;
    if (c != NULL)
    {
        c->fin_flags |= bit;
        if (c->fin_flags == 3)
        {
            *pp = c->next;
            rev_unlink(c);
            free(c);
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

void cleanup_stale_connections(void)
{
    ULONGLONG now = GetTickCount64();

    for (int i = 0; i < CONNECTION_HASH_SIZE; i++)
    {
        // A concurrent close can free the node that owns conn_ptr. Keep
        // the entire bucket walk, including removal, under the same lock.
        AcquireSRWLockExclusive(&lock);
        CONNECTION_INFO **conn_ptr = &connection_hash_table[i];

        while (*conn_ptr != NULL)
        {
            if (now > (*conn_ptr)->last_activity && now - (*conn_ptr)->last_activity > CONNECTION_STALE_TIMEOUT_MS)
            {
                CONNECTION_INFO *to_free = *conn_ptr;
                *conn_ptr = (*conn_ptr)->next;
                rev_unlink(to_free);              // must run under the exclusive lock
                free(to_free);
            }
            else
            {
                conn_ptr = &(*conn_ptr)->next;
            }
        }
        ReleaseSRWLockExclusive(&lock);
    }

    AcquireSRWLockExclusive(&lock);
    int logged_count = 0;
    LOGGED_CONNECTION *temp = logged_connections;
    while (temp != NULL) { logged_count++; temp = temp->next; }

    if (logged_count > 100)
    {
        temp = logged_connections;
        for (int i = 0; i < 99 && temp != NULL; i++)
            temp = temp->next;

        if (temp != NULL)
        {
            LOGGED_CONNECTION *to_free_list = temp->next;
            temp->next = NULL;
            while (to_free_list != NULL)
            {
                LOGGED_CONNECTION *next = to_free_list->next;
                free(to_free_list);
                to_free_list = next;
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
}

// Check if connection already logged (deduplication)
BOOL is_connection_already_logged(DWORD pid, UINT32 dest_ip, UINT16 dest_port, RuleAction action)
{
    BOOL found = FALSE;
    AcquireSRWLockShared(&lock);

    LOGGED_CONNECTION *logged = logged_connections;
    while (logged != NULL)
    {
        if (logged->pid == pid &&
            logged->dest_ip == dest_ip &&
            logged->dest_port == dest_port &&
            logged->action == action)
        {
            found = TRUE;
            break;
        }
        logged = logged->next;
    }

    ReleaseSRWLockShared(&lock);
    return found;
}

void add_logged_connection(DWORD pid, UINT32 dest_ip, UINT16 dest_port, RuleAction action)
{
    AcquireSRWLockExclusive(&lock);

    // Use the running counter instead of re-walking the whole list on every add.
    if (g_logged_count >= 100)
    {
        LOGGED_CONNECTION *temp = logged_connections;
        for (int i = 0; i < 98 && temp != NULL; i++)
            temp = temp->next;

        if (temp != NULL && temp->next != NULL)
        {
            LOGGED_CONNECTION *to_free_list = temp->next;
            temp->next = NULL;

            int freed = 0;
            ReleaseSRWLockExclusive(&lock);
            while (to_free_list != NULL)
            {
                LOGGED_CONNECTION *next = to_free_list->next;
                free(to_free_list);
                to_free_list = next;
                freed++;
            }
            AcquireSRWLockExclusive(&lock);
            g_logged_count -= freed;
        }
    }

    LOGGED_CONNECTION *logged = (LOGGED_CONNECTION *)malloc(sizeof(LOGGED_CONNECTION));
    if (logged != NULL)
    {
        logged->pid = pid;
        logged->dest_ip = dest_ip;
        logged->dest_port = dest_port;
        logged->action = action;
        logged->next = logged_connections;
        logged_connections = logged;
        g_logged_count++;
    }

    ReleaseSRWLockExclusive(&lock);
}

void clear_logged_connections(void)
{
    AcquireSRWLockExclusive(&lock);

    while (logged_connections != NULL)
    {
        LOGGED_CONNECTION *to_free = logged_connections;
        logged_connections = logged_connections->next;
        free(to_free);
    }
    g_logged_count = 0;

    ReleaseSRWLockExclusive(&lock);
}

