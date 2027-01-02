#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "game_matching.h"
#include "game_p2p.h"
#include <string.h>
#include "rpcn.h"
#include "rpcn_proto.h"
#include "settings.h"

enum {
    SERVER_LIST = 12, WORLD_LIST, CREATE_ROOM, JOIN_ROOM, LEAVE_ROOM, SEARCH_ROOM,
    EXTERNAL_LIST, SET_EXTERNAL, GET_INTERNAL, SET_INTERNAL, GET_MEMBER, SET_MEMBER,
    SET_USER, EXTERNAL_MEMBERS = 62, SERVER_INFO = 256,
    INVALID = 0x8002230a, CONTEXT_MISSING = 0x80022306, NOT_STARTED = 0x80022308,
    SIGNED_OUT = 0x80022334, NOT_SUPPORTED = 0x8002232e,
    BUFFER_SMALL = 0x8002231b, CONNECTION_CLOSED = 0x80022322,
    QUEUE_FULL = 0x8002231f, EVENT_MISSING = 0x80022339, REQUEST_MISSING = 0x80022330,
    ABORTED = 0x8002232f, SERVER_FAILURE = 0x80022b05,
    MAX_REQUESTS = 32, MAX_SERVERS = 256, MAX_ITEMS = 64,
    PACKET_CAP = 32768, REPLY_CAP = 131072, POINTER_CAP = 4096
};

_Static_assert(CREATE_ROOM == RPCN_PROTO_CREATE && JOIN_ROOM == RPCN_PROTO_JOIN, "RPCN commands");
_Static_assert(LEAVE_ROOM == RPCN_PROTO_LEAVE && EXTERNAL_LIST == RPCN_PROTO_EXTERNAL_LIST &&
               SET_EXTERNAL == RPCN_PROTO_SET_EXTERNAL && GET_INTERNAL == RPCN_PROTO_GET_INTERNAL &&
               SET_INTERNAL == RPCN_PROTO_SET_INTERNAL, "RPCN room data commands");
_Static_assert(GET_MEMBER == RPCN_PROTO_GET_MEMBER && SET_MEMBER == RPCN_PROTO_SET_MEMBER &&
               SET_USER == RPCN_PROTO_SET_USER && EXTERNAL_MEMBERS == RPCN_PROTO_EXTERNAL_MEMBERS,
               "RPCN member commands");
_Static_assert(MAX_ITEMS == RPCN_PROTO_ITEMS && PACKET_CAP - 16 == RPCN_MATCH_REQUEST_MAX &&
               REPLY_CAP - 5 == RPCN_MATCH_REPLY_MAX, "RPCN matching ABI limits");

typedef struct {
    uint8_t* bytes;
    uint32_t pointers[POINTER_CAP];
    uint32_t size, count;
    int error;
} EventData;

typedef struct {
    MatchingEvent event;
    unsigned command, server;
    RpcnJob* job;
    EventData data;
    int used, delivered;
} Request;

typedef struct {
    uint16_t id, servers[MAX_SERVERS];
    uint32_t started, callback, argument, context_event, context_error;
    uint32_t room_callback, room_argument, request_callback, request_argument;
    uint32_t signal_callback, signal_argument;
    uint16_t app_request_id;
    uint64_t room;
    unsigned server_count, generation;
    int restart;
    uint32_t sole_world;
    RpcnJob* discovery;
    char title[12], npid[RPCN_NPID_SIZE];
} Context;

static SRWLOCK lock = SRWLOCK_INIT;
static Context context;

// Only a successful create can arm the OEL guards. Losing a peer must
// never turn a multiplayer mission into a solo mission.
static volatile LONG solo_sortie;

int ppu_solo_sortie(void)
{
    return InterlockedCompareExchange(&solo_sortie, 0, 0);
}

static void end_room(void)
{
    InterlockedExchange(&solo_sortie, 0);
    if (context.room) fprintf(stderr, "[NP2] t=%llu ctx=%u end room=%llu\n", GetTickCount64(), context.id, context.room);
    context.room = 0;
}

static void observe_room(unsigned command, uint8_t* bytes, uint32_t at)
{
    uint64_t room = PPU_LD(bytes, at + 16);
    if (command == CREATE_ROOM || command == JOIN_ROOM) context.room = room;
    if (room != context.room) return;
    uint32_t me = PPU_LW(bytes, at + 44);
    uint32_t owner = PPU_LW(bytes, at + 48);
    if (command == CREATE_ROOM || command == JOIN_ROOM || command == GET_INTERNAL)
        fprintf(stderr, "[NP2] t=%llu ctx=%u room=%llu member=%u owner=%u\n", GetTickCount64(), context.id, room,
                me ? PPU_LH(bytes, me + 56) : 0, owner ? PPU_LH(bytes, owner + 56) : 0);
    int alone = room && PPU_LW(bytes, at + 40) == 1 && me && me == owner;
    if (command == CREATE_ROOM)
        InterlockedExchange(&solo_sortie, alone && settings_at_start(SETTING_SOLO_SORTIE));
    else if (command == JOIN_ROOM || !alone)
        InterlockedExchange(&solo_sortie, 0);
}

// The game resolves a signaling member against the last room snapshot before
// using its address. Keep no pointers into the short-lived event arena.
typedef struct {
    uint16_t id;
    uint8_t member[80], attribute[24], payload[64];
    uint32_t length;
} LocalMember;
static LocalMember members_cache[MAX_ITEMS];

static LocalMember* cached_member(uint16_t id)
{
    for (unsigned i = 0; i < MAX_ITEMS; i++)
        if (members_cache[i].id == id) return &members_cache[i];
    return NULL;
}

static void cache_member(uint8_t* bytes, uint32_t at)
{
    uint16_t id = PPU_LH(bytes, at + 56);
    LocalMember* m = cached_member(id);
    if (!m) m = cached_member(0);
    if (!m || !id) return;
    *m = (LocalMember){.id = id};
    memcpy(m->member, bytes + at, 80);
    PPU_STW(m->member, 0, 0);
    memset(m->member + 40, 0, 8);
    PPU_STW(m->member, 60, 0);
    memset(m->member + 72, 0, 8);
    uint32_t attr = PPU_LW(bytes, at + 72);
    if (!attr || PPU_LH(bytes, attr + 8) != 0x59) return;
    uint32_t len = PPU_LW(bytes, attr + 16);
    if (len > sizeof(m->payload)) return;
    memcpy(m->attribute, bytes + attr, 24);
    memcpy(m->payload, bytes + PPU_LW(bytes, attr + 12), len);
    m->length = len;
}

static void cache_room(uint8_t* bytes, uint32_t at)
{
    memset(members_cache, 0, sizeof(members_cache));
    uint32_t first = PPU_LW(bytes, at + 36);
    for (unsigned i = 0; i < PPU_LW(bytes, at + 40); i++)
        cache_member(bytes, first + i * 80);
}
static Request requests[MAX_REQUESTS];
static uint32_t next_request = 1, next_key = 0x1000;
static uint16_t next_context = 1;

static int range(uint64_t size, uint32_t addr, uint32_t length)
{
    return addr && (uint64_t)addr + length <= size;
}

static uint64_t read_le(const uint8_t* bytes, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; i++) value |= (uint64_t)bytes[i] << (i * 8);
    return value;
}

static void write_le(uint8_t* bytes, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; i++) bytes[i] = (uint8_t)(value >> (i * 8));
}

static void clear_request(Request* request)
{
    rpcn_job_release(request->job);
    free(request->data.bytes);
    memset(request, 0, sizeof(*request));
}

static void clear_context(void)
{
    rpcn_job_release(context.discovery);
    for (unsigned i = 0; i < MAX_REQUESTS; i++) clear_request(&requests[i]);
    p2p_reset();
    end_room();
    memset(members_cache, 0, sizeof(members_cache));
    context = (Context){0};
}

static uint32_t start_discovery(void)
{
    unsigned generation;
    RpcnProfile profile;
    if (rpcn_session(&generation) != RPCN_ONLINE || !rpcn_profile(&profile) ||
        strcmp(context.npid, profile.npid)) return SIGNED_OUT;
    context.discovery = rpcn_submit_session(generation, SERVER_LIST, context.title, 12, 3 + 2 * MAX_SERVERS);
    if (!context.discovery) return SIGNED_OUT;
    context.generation = generation;
    context.started = 2;
    context.restart = 0;
    return 0;
}

// A successful login is a new RPCN session even when the guest missed the
// entire reconnect interval. Only rediscover servers, never replay room work.
static void check_session(void)
{
    if (!context.id) return;
    unsigned generation;
    enum RpcnStatus state = rpcn_session(&generation);
    if (state == RPCN_FAILED) context.restart = 0;
    if (!context.started) return;
    if (state == RPCN_ONLINE && generation == context.generation) return;
    if (state == RPCN_RECONNECTING && context.started == 1 &&
        context.room && p2p_room_live()) return;

    fprintf(stderr, "[NP2] t=%llu retiring ctx=%u gen=%u room=%llu state=%d\n",
            GetTickCount64(), context.id, context.generation, context.room, state);
    rpcn_job_release(context.discovery);
    context.discovery = NULL;
    for (unsigned i = 0; i < MAX_REQUESTS; i++) {
        Request* req = &requests[i];
        if (!req->used || req->delivered) continue;
        rpcn_job_release(req->job);
        req->job = NULL;
        if (!req->event.error) req->event.error = CONNECTION_CLOSED;
    }
    end_room();
    memset(members_cache, 0, sizeof(members_cache));
    context.server_count = context.sole_world = 0;
    context.context_event = context.started == 2 ? 0x6f01 : 0x6f03;
    context.context_error = CONNECTION_CLOSED;
    context.restart = state == RPCN_RECONNECTING || state == RPCN_ONLINE;
    context.started = 0;
}

static int finish_discovery(int wait)
{
    if (!context.discovery) return context.started == 1;
    const uint8_t* reply;
    size_t size;
    if (!rpcn_job_result(context.discovery, wait, &reply, &size)) return 0;
    if (reply && size >= 3 && !reply[0]) {
        unsigned count = (unsigned)read_le(reply + 1, 2);
        if (count <= MAX_SERVERS && size == 3 + 2 * count) {
            context.server_count = count;
            for (unsigned i = 0; i < count; i++)
                context.servers[i] = (uint16_t)read_le(reply + 3 + i * 2, 2);
            context.started = 1;
        }
    }
    if (context.started != 1) context.started = 0;
    rpcn_job_release(context.discovery);
    context.discovery = NULL;
    fprintf(stderr, "[NP2] t=%llu ctx=%u started=%u\n", GetTickCount64(), context.id, context.started);
    context.context_event = context.started ? 0x6f02 : 0x6f01;
    context.context_error = context.started ? 0 : CONNECTION_CLOSED;
    return context.started != 0;
}

/* The guest receives a contiguous block. Pointer fields hold offsets until
   GetEventData copies the block into the caller's guest allocation. */
static uint32_t allocate(EventData* data, uint32_t size, uint32_t align)
{
    uint32_t offset = (data->size + align - 1) & ~(align - 1);
    if (!data->bytes || size > REPLY_CAP - offset) {
        data->error = 1;
        return 0;
    }
    data->size = offset + size;
    return offset;
}

static void point(EventData* data, uint32_t offset, uint32_t target)
{
    if (data->error) return;
    if (data->count == POINTER_CAP) {
        data->error = 1;
        return;
    }
    PPU_STW(data->bytes, offset, target);
    data->pointers[data->count++] = offset;
}

static uint32_t array(EventData* data, uint32_t ptr, uint32_t count_at,
                      unsigned count, uint32_t stride, uint32_t align)
{
    if (!count || data->error) return 0;
    uint32_t offset = allocate(data, count * stride, align);
    point(data, ptr, offset);
    if (!data->error) PPU_STW(data->bytes, count_at, count);
    return offset;
}

typedef struct { const uint8_t* data; size_t size; } ByteView;
typedef struct { uint8_t* data; size_t size, capacity; } PacketBuffer;

static void copy_bytes(EventData* data, uint32_t field, ByteView bytes, uint32_t limit)
{
    if (!bytes.size || data->error) return;
    if (bytes.size > limit) {
        data->error = 1;
        return;
    }
    uint32_t at = allocate(data, (uint32_t)bytes.size, 4);
    point(data, field, at);
    if (!data->error) memcpy(data->bytes + at, bytes.data, bytes.size);
}

static void copy_string(EventData* data, uint32_t field, ByteView str, uint32_t capacity)
{
    if (!str.size || data->error) return;
    uint32_t at = allocate(data, capacity, 4);
    point(data, field, at);
    if (!data->error) {
        size_t count = str.size < capacity - 1 ? str.size : capacity - 1;
        memcpy(data->bytes + at, str.data, count);
    }
}

static ByteView proto_view(RpcnProtoBytes bytes)
{
    return (ByteView){bytes.data, bytes.size};
}

static int store_group(EventData* data, uint32_t at, const RpcnProtoGroup* group)
{
    if (data->error || group->label.size > 8) return 0;
    uint8_t* b = data->bytes;
    b[at] = group->id;
    b[at + 1] = group->password;
    b[at + 2] = group->label.size != 0;
    if (group->label.size) memcpy(b + at + 4, group->label.data, group->label.size);
    PPU_STW(b, at + 12, group->slots);
    PPU_STW(b, at + 16, group->members);
    return 1;
}

static int store_internal_attrs(EventData* data, uint32_t pair, const RpcnProtoInternalAttr* attrs,
                                uint32_t count, int room)
{
    if (count > MAX_ITEMS) return 0;
    uint32_t at = array(data, pair, pair + 4, count, 24, 8);
    for (uint32_t i = 0; i < count && !data->error; ++i, at += 24) {
        const RpcnProtoInternalAttr* attr = &attrs[i];
        PPU_STD(data->bytes, at, attr->updated);
        if (room) PPU_STH(data->bytes, at + 8, attr->author);
        uint32_t entry = at + (room ? 12 : 8);
        PPU_STH(data->bytes, entry, attr->id);
        PPU_STW(data->bytes, entry + 8, attr->bytes.size);
        copy_bytes(data, entry + 4, proto_view(attr->bytes), RPCN_PROTO_BIN_MAX);
    }
    return !data->error;
}

static int store_member(EventData* data, uint32_t at, const RpcnProtoMember* m)
{
    if (data->error || !m->npid.size || m->npid.size >= RPCN_NPID_SIZE) return 0;
    uint8_t* b = data->bytes;
    memcpy(b + at + 4, m->npid.data, m->npid.size);
    copy_string(data, at + 40, proto_view(m->name), 52);
    copy_string(data, at + 44, proto_view(m->avatar), 128);
    PPU_STD(b, at + 48, m->joined);
    PPU_STH(b, at + 56, m->id);
    b[at + 58] = m->team;
    if (m->has_group) {
        uint32_t g = allocate(data, 20, 4);
        point(data, at + 60, g);
        if (!store_group(data, g, &m->group)) return 0;
    }
    b[at + 64] = m->nat;
    PPU_STW(b, at + 68, m->flags);
    return store_internal_attrs(data, at + 72, m->attrs, m->attr_count, 0);
}

static int store_snapshot(EventData* data, const RpcnProtoInternalRoom* room, uint32_t header)
{
    if (!room || !room->room || room->member_count > MAX_ITEMS || room->group_count > MAX_ITEMS ||
        room->peer_count > MAX_ITEMS || (room->member_count && !room->members)) return 0;
    allocate(data, header, 4);
    uint32_t at = allocate(data, 72, 8);
    point(data, 0, at);
    if (data->error) return 0;
    uint8_t* b = data->bytes;
    PPU_STH(b, at, room->server);
    PPU_STW(b, at + 4, room->world);
    PPU_STD(b, at + 8, room->lobby);
    PPU_STD(b, at + 16, room->room);
    PPU_STD(b, at + 24, room->password_mask);
    PPU_STW(b, at + 32, room->max_slots);
    uint32_t first = array(data, at + 36, at + 40, room->member_count, 80, 8);
    for (uint32_t i = 0; i < room->member_count; ++i) {
        uint32_t cur = first + i * 80;
        if (!store_member(data, cur, &room->members[i])) return 0;
        if (i + 1 < room->member_count) point(data, cur, cur + 80);
        if (!_stricmp((const char*)b + cur + 4, context.npid)) point(data, at + 44, cur);
        if (room->members[i].id == room->owner) point(data, at + 48, cur);
    }
    PPU_STW(b, at + 60, room->flags);
    uint32_t g = array(data, at + 52, at + 56, room->group_count, 20, 4);
    for (uint32_t i = 0; i < room->group_count; ++i)
        if (!store_group(data, g + 20 * i, &room->groups[i])) return 0;
    if (!store_internal_attrs(data, at + 64, room->attrs, room->attr_count, 1)) return 0;

    return 1;
}

static int32_t __cdecl internal_results(void* opaque, const RpcnProtoInternalRoom* room)
{
    return store_snapshot(opaque, room, 4);
}

static int32_t __cdecl enter_results(void* opaque, const RpcnProtoInternalRoom* room)
{
    if (!internal_results(opaque, room)) return 0;
    uint8_t* b = ((EventData*)opaque)->bytes;
    uint32_t at = PPU_LW(b, 0), first = PPU_LW(b, at + 36);
    // Publish the new snapshot only after every guest allocation succeeded.
    p2p_reset();
    cache_room(b, at);
    for (uint32_t i = 0; i < room->peer_count; ++i) {
        const RpcnProtoPeer* peer = &room->peers[i];
        for (uint32_t j = 0; j < room->member_count; ++j)
            if (room->members[j].id == peer->id)
                p2p_join(peer->id, (char*)b + first + j * 80 + 4, peer->endpoint.ip, peer->endpoint.port);
    }
    return 1;
}

static void search_bins(EventData* data, uint32_t field, const RpcnProtoBinAttr* attrs, uint32_t count)
{
    uint32_t at = array(data, field, field + 4, count, 12, 4);
    for (uint32_t i = 0; i < count && !data->error; ++i, at += 12) {
        PPU_STH(data->bytes, at, attrs[i].id);
        PPU_STW(data->bytes, at + 8, attrs[i].bytes.size);
        copy_bytes(data, at + 4, proto_view(attrs[i].bytes), RPCN_PROTO_BIN_MAX);
    }
}

// All views are borrowed only during this call. EventData owns the guest
// bytes and offset list until GetEventData relocates them or the event expires.
static int store_external_list(EventData* data, const RpcnProtoRoom* rooms, uint32_t count,
                               int search, uint32_t start, uint32_t total)
{
    if (count > MAX_ITEMS || (count && !rooms)) return 0;
    allocate(data, search ? 16 : 8, 4);
    if (data->error) return 0;
    uint8_t* b = data->bytes;
    if (search) {
        PPU_STW(b, 0, start);
        PPU_STW(b, 4, total);
    }
    uint32_t at = array(data, search ? 12 : 0, search ? 8 : 4, count, 88, 8);
    for (uint32_t i = 0; i < count && !data->error; ++i, at += 88) {
        const RpcnProtoRoom* r = &rooms[i];
        if (r->npid.size >= RPCN_NPID_SIZE || r->group_count > MAX_ITEMS ||
            r->int_count > MAX_ITEMS || r->searchable_count > MAX_ITEMS || r->bin_count > MAX_ITEMS)
            return 0;
        PPU_STH(b, at + 4, r->server);
        PPU_STW(b, at + 8, r->world);
        PPU_STH(b, at + 12, r->public_slots);
        PPU_STH(b, at + 14, r->private_slots);
        PPU_STD(b, at + 16, r->lobby);
        PPU_STD(b, at + 24, r->room);
        PPU_STH(b, at + 32, r->open_public);
        PPU_STH(b, at + 34, r->max_slots);
        PPU_STH(b, at + 36, r->open_private);
        PPU_STH(b, at + 38, r->members);
        PPU_STD(b, at + 40, r->password_mask);
        PPU_STW(b, at + 60, r->flags);
        if (r->npid.size) {
            uint32_t owner = allocate(data, 44, 4);
            point(data, at + 48, owner);
            if (data->error) return 0;
            memcpy(b + owner, r->npid.data, r->npid.size);
            copy_string(data, owner + 36, proto_view(r->name), 52);
            copy_string(data, owner + 40, proto_view(r->avatar), 128);
        }
        uint32_t g = array(data, at + 52, at + 56, r->group_count, 20, 4);
        for (uint32_t j = 0; j < r->group_count && !data->error; ++j, g += 20) {
            if (!store_group(data, g, &r->groups[j])) return 0;
        }
        uint32_t a = array(data, at + 64, at + 68, r->int_count, 8, 4);
        for (uint32_t j = 0; j < r->int_count && !data->error; ++j, a += 8) {
            PPU_STH(b, a, r->ints[j].id);
            PPU_STW(b, a + 4, r->ints[j].value);
        }
        search_bins(data, at + 72, r->searchable, r->searchable_count);
        search_bins(data, at + 80, r->bins, r->bin_count);
        if (i + 1 < count) point(data, at, at + 88);
    }
    return !data->error;
}

static int32_t __cdecl search_results(void* opaque, uint32_t start, uint32_t total,
                                     const RpcnProtoRoom* rooms, uint32_t count)
{
    return store_external_list(opaque, rooms, count, 1, start, total);
}

static int32_t __cdecl external_results(void* opaque, uint32_t start, uint32_t total,
                                       const RpcnProtoRoom* rooms, uint32_t count)
{
    (void)start;
    (void)total;
    return store_external_list(opaque, rooms, count, 0, 0, 0);
}

static int32_t __cdecl member_result(void* opaque, const RpcnProtoMember* members, uint32_t count)
{
    EventData* data = opaque;
    if (!members || count != 1) return 0;
    allocate(data, 4, 4);
    uint32_t at = allocate(data, 80, 8);
    point(data, 0, at);
    return store_member(data, at, members);
}

static int32_t __cdecl external_members(void* opaque, const RpcnProtoMember* members, uint32_t count)
{
    EventData* data = opaque;
    if (count > MAX_ITEMS || (count && !members)) return 0;
    allocate(data, 8, 4);
    uint32_t at = array(data, 0, 4, count, 64, 8);
    for (uint32_t i = 0; i < count && !data->error; ++i, at += 64) {
        const RpcnProtoMember* m = &members[i];
        if (!m->npid.size || m->npid.size >= RPCN_NPID_SIZE) return 0;
        memcpy(data->bytes + at + 4, m->npid.data, m->npid.size);
        copy_string(data, at + 40, proto_view(m->name), 52);
        copy_string(data, at + 44, proto_view(m->avatar), 128);
        PPU_STD(data->bytes, at + 48, m->joined);
        data->bytes[at + 56] = m->role;
        if (i + 1 < count) point(data, at, at + 64);
    }
    return !data->error;
}

typedef struct {
    EventData* data;
    unsigned type;
    RpcnProtoEndpoint endpoint;
} NoticeTarget;

static int32_t __cdecl store_notice(void* opaque, const RpcnProtoNotice* notice)
{
    NoticeTarget* target = opaque;
    EventData* data = target->data;
    unsigned type = target->type;
    if (type == 3) return store_snapshot(data, notice->snapshot, 36);
    if (notice->presence.size > 16) return 0;
    allocate(data, type == 4 ? 24 : 28, 4);
    if (data->error) return 0;
    if (type == 2) {
        data->bytes[0] = notice->cause;
        PPU_STW(data->bytes, 4, (uint32_t)notice->error);
    } else {
        uint32_t at = allocate(data, 80, 8);
        point(data, 0, at);
        if (!notice->member || !store_member(data, at, notice->member)) return 0;
        if (type <= 1) data->bytes[4] = notice->cause;
    }
    if (type <= 2) {
        if (notice->presence.size) memcpy(data->bytes + 8, notice->presence.data, notice->presence.size);
        PPU_STW(data->bytes, 24, notice->presence.size);
    }
    target->endpoint = notice->endpoint;
    return 1;
}

static uint32_t rpcn_error(unsigned code)
{
    switch (code) {
    case 0: return 0;
    case 3: return 0x80022b01;
    case 14: return 0x80022b13;
    case 15: return 0x80022b30;
    case 16: return 0x80022b19;
    case 17: return 0x80022b17;
    case 18: return 0x80022b2b;
    case 19: return 0x80022b29;
    case 20: return 0x80022b2a;
    case 21: return 0x80022b1b;
    case 22: return 0x80022b2c;
    case 23: return 0x80022b07;
    case 26: return 0x80022b1c;
    case 27: return 0x80022b08;
    default: return SERVER_FAILURE;
    }
}

static uint32_t decode_reply(Request* request, const uint8_t* reply, size_t size)
{
    unsigned command = request->command;
    if (command == WORLD_LIST) context.sole_world = 0;
    if (!reply || !size) return CONNECTION_CLOSED;
    uint32_t error = rpcn_error(reply[0]);
    if (error) return error;
    if (command == SET_USER || command == SET_EXTERNAL ||
        command == SET_INTERNAL || command == SET_MEMBER) return size == 1 ? 0 : SERVER_FAILURE;

    EventData* data = &request->data;
    data->bytes = calloc(1, REPLY_CAP);
    if (!data->bytes) return 0x80022301;
    if (command == SERVER_INFO) {
        allocate(data, 4, 4);
        PPU_STH(data->bytes, 0, (uint16_t)request->server);
        data->bytes[2] = 2;
        for (unsigned i = 0; i < context.server_count; i++)
            if (context.servers[i] == request->server) data->bytes[2] = 1;
        return 0;
    }
    if (command == WORLD_LIST) {
        if (size < 5) return SERVER_FAILURE;
        uint64_t count = read_le(reply + 1, 4);
        if (count > MAX_SERVERS || size != 5 + 4 * count) return SERVER_FAILURE;
        if (context.server_count == 1 && request->server == context.servers[0] && count == 1)
            context.sole_world = (uint32_t)read_le(reply + 5, 4);
        allocate(data, 8, 4);
        uint32_t at = array(data, 0, 4, (unsigned)count, 60, 4);
        for (unsigned i = 0; i < count; i++)
            PPU_STW(data->bytes, at + i * 60, (uint32_t)read_le(reply + 5 + i * 4, 4));
        return 0;
    }
    if (command == LEAVE_ROOM) {
        if (size != 9) return SERVER_FAILURE;
        allocate(data, 8, 8);
        PPU_STD(data->bytes, 0, read_le(reply + 1, 8));
        return 0;
    }
    if (size < 5 || read_le(reply + 1, 4) != size - 5) return SERVER_FAILURE;
    const RpcnProtoApi* api = rpcn_proto_load();
    if (!api || size - 5 > RPCN_MATCH_REPLY_MAX) return SERVER_FAILURE;
    const uint8_t* msg = reply + 5;
    uint32_t n = (uint32_t)(size - 5);
    int ok;
    switch (command) {
    case GET_MEMBER: case EXTERNAL_MEMBERS:
        ok = api->decode_members(command, msg, n,
            command == GET_MEMBER ? member_result : external_members, data);
        break;
    case GET_INTERNAL: ok = api->decode_internal(msg, n, internal_results, data); break;
    case EXTERNAL_LIST: ok = api->decode_external(msg, n, external_results, data); break;
    case SEARCH_ROOM: ok = api->decode_search(msg, n, search_results, data); break;
    case CREATE_ROOM: case JOIN_ROOM:
        ok = api->decode_enter(command, msg, n, enter_results, data);
        break;
    default: return SERVER_FAILURE;
    }
    return ok ? 0 : SERVER_FAILURE;
}

typedef struct { uint8_t* base; uint64_t size; } Guest;

static uint32_t word(Guest g, uint32_t at) { return PPU_LW(g.base, at); }
static uint64_t quad(Guest g, uint32_t at) { return PPU_LD(g.base, at); }
static uint16_t half(Guest g, uint32_t at) { return PPU_LH(g.base, at); }

static int span(Guest g, uint32_t at, uint32_t count, uint32_t stride)
{
    return !count || (count <= MAX_ITEMS && range(g.size, at, count * stride));
}

static uint32_t room_world(uint32_t world, uint64_t lobby)
{
    return !lobby && context.sole_world ? context.sole_world : world;
}

static int read_guest_bins(Guest g, uint32_t pair, RpcnProtoBins* out)
{
    uint32_t a = word(g, pair);
    out->count = word(g, pair + 4);
    if (!span(g, a, out->count, 12)) return 0;
    for (uint32_t i = 0; i < out->count; ++i, a += 12) {
        uint32_t ptr = word(g, a + 4), len = word(g, a + 8);
        if (len > RPCN_PROTO_BIN_MAX || (len && !range(g.size, ptr, len))) return 0;
        out->items[i].id = half(g, a);
        out->items[i].bytes = (RpcnProtoBytes){len ? g.base + ptr : NULL, len};
    }
    return 1;
}

static int enter_users(Guest g, uint32_t pair, RpcnProtoBytes* users, uint32_t* count)
{
    uint32_t a = word(g, pair);
    *count = word(g, pair + 4);
    if (!span(g, a, *count, 36)) return 0;
    for (uint32_t i = 0; i < *count; ++i, a += 36) {
        const uint8_t* id = g.base + a;
        const uint8_t* end = memchr(id, 0, RPCN_NPID_SIZE);
        if (!end || end == id) return 0;
        users[i] = (RpcnProtoBytes){id, (uint32_t)(end - id)};
    }
    return 1;
}

static int enter_eight(Guest g, uint32_t field, RpcnProtoBytes* out)
{
    uint32_t ptr = word(g, field);
    if (!ptr) return 1;
    if (!range(g.size, ptr, 8)) return 0;
    *out = (RpcnProtoBytes){g.base + ptr, 8};
    return 1;
}

static int encode_enter_request(const RpcnProtoApi* api, unsigned command, PacketBuffer* w, Guest g, uint32_t p)
{
    RpcnProtoEnter r = {0};
    if (command == CREATE_ROOM) {
        r.lobby = quad(g, p + 8);
        r.world = room_world(word(g, p), r.lobby);
        r.max_slots = word(g, p + 16);
        r.flags = word(g, p + 20);
        if (!read_guest_bins(g, p + 24, &r.internal) || !read_guest_bins(g, p + 40, &r.searchable) ||
            !read_guest_bins(g, p + 48, &r.external) || !read_guest_bins(g, p + 92, &r.member) ||
            !enter_eight(g, p + 56, &r.password) || !enter_eight(g, p + 88, &r.label) ||
            !enter_users(g, p + 72, r.allowed, &r.allowed_count) ||
            !enter_users(g, p + 80, r.blocked, &r.blocked_count)) return 0;
        uint32_t a = word(g, p + 32);
        r.int_count = word(g, p + 36);
        if (!span(g, a, r.int_count, 8)) return 0;
        for (uint32_t i = 0; i < r.int_count; ++i, a += 8) {
            r.ints[i].id = half(g, a);
            r.ints[i].value = word(g, a + 4);
        }
        a = word(g, p + 60);
        r.group_count = word(g, p + 64);
        if (!span(g, a, r.group_count, 16)) return 0;
        for (uint32_t i = 0; i < r.group_count; ++i, a += 16) {
            r.groups[i].slots = word(g, a);
            if (g.base[a + 4]) r.groups[i].label = (RpcnProtoBytes){g.base + a + 5, 8};
            r.groups[i].password = !!g.base[a + 13];
        }
        uint32_t mask = word(g, p + 68), opt = word(g, p + 104);
        if ((mask && !range(g.size, mask, 8)) || (opt && !range(g.size, opt, 8))) return 0;
        if (mask) r.password_mask = quad(g, mask);
        r.team = g.base[p + 100];
        r.has_signal = opt || context.signal_callback;
        r.topology = opt ? g.base[opt] : 1;
        r.signal_flags = opt ? g.base[opt + 1] : 0;
        r.hub = opt ? half(g, opt + 2) : 0;
    } else {
        r.room = quad(g, p);
        if (!enter_eight(g, p + 8, &r.password) || !enter_eight(g, p + 12, &r.label) ||
            !read_guest_bins(g, p + 16, &r.member)) return 0;
        uint32_t len = word(g, p + 40);
        if (len > 16) return 0;
        r.presence = (RpcnProtoBytes){g.base + p + 24, len};
        r.team = g.base[p + 44];
    }
    int32_t n = api->encode_enter(command, &r, w->data, (uint32_t)w->capacity);
    if (n < 0 || (size_t)n > w->capacity) return 0;
    w->size = (size_t)n;
    return 1;
}

static int encode_room_request(const RpcnProtoApi* api, unsigned command, PacketBuffer* w, Guest g, uint32_t p)
{
    RpcnProtoRoomRequest r = {0};
    uint32_t pair = 0;
    if (command != EXTERNAL_LIST && command != SET_USER) r.room = quad(g, p);
    switch (command) {
    case GET_MEMBER:
        r.member_id = half(g, p + 8);
        pair = p + 16;
        break;
    case SET_MEMBER:
        r.member_id = half(g, p + 8);
        r.team = g.base[p + 10];
        if (!read_guest_bins(g, p + 24, &r.bins)) return 0;
        break;
    case SET_USER:
        r.server = half(g, p);
        if (!read_guest_bins(g, p + 4, &r.bins)) return 0;
        break;
    case LEAVE_ROOM:
        r.presence = (RpcnProtoBytes){g.base + p + 8, word(g, p + 24)};
        if (r.presence.size > 16) return 0;
        break;
    case EXTERNAL_LIST: {
        uint32_t addr = word(g, p);
        r.room_count = word(g, p + 4);
        if (!span(g, addr, r.room_count, 8)) return 0;
        for (uint32_t i = 0; i < r.room_count; ++i) r.rooms[i] = quad(g, addr + i * 8);
        pair = p + 8;
        break;
    }
    case SET_EXTERNAL: {
        uint32_t addr = word(g, p + 8);
        r.int_count = word(g, p + 12);
        if (!span(g, addr, r.int_count, 8) || !read_guest_bins(g, p + 16, &r.searchable) ||
            !read_guest_bins(g, p + 24, &r.bins)) return 0;
        for (uint32_t i = 0; i < r.int_count; ++i, addr += 8) {
            r.ints[i].id = half(g, addr);
            r.ints[i].value = word(g, addr + 4);
        }
        break;
    }
    case GET_INTERNAL:
        pair = p + 8;
        break;
    case SET_INTERNAL: {
        r.flag_filter = word(g, p + 8);
        r.flags = word(g, p + 12);
        uint32_t addr = word(g, p + 24), mask = word(g, p + 32);
        r.group_count = word(g, p + 28);
        if (!read_guest_bins(g, p + 16, &r.bins) || !span(g, addr, r.group_count, 3)) return 0;
        for (uint32_t i = 0; i < r.group_count; ++i, addr += 3) {
            r.groups[i].id = g.base[addr];
            r.groups[i].password = !!g.base[addr + 1];
        }
        if (mask) {
            if (!range(g.size, mask, 8)) return 0;
            r.has_mask = 1;
            r.password_mask = quad(g, mask);
        }
        pair = p + 36;
        break;
    }
    default: return 0;
    }
    if (pair) {
        uint32_t addr = word(g, pair);
        r.id_count = word(g, pair + 4);
        if (!span(g, addr, r.id_count, 2)) return 0;
        for (uint32_t i = 0; i < r.id_count; ++i) r.ids[i] = half(g, addr + i * 2);
    }
    int32_t n = api->encode_room(command, &r, w->data, (uint32_t)w->capacity);
    if (n < 0 || (size_t)n > w->capacity) return 0;
    w->size = (size_t)n;
    return 1;
}

static int encode_search_request(const RpcnProtoApi* api, PacketBuffer* w, Guest g, uint32_t p)
{
    RpcnProtoSearch req = {0};
    req.option = (int32_t)word(g, p);
    req.lobby = quad(g, p + 8);
    req.world = room_world(word(g, p + 4), req.lobby);
    req.start = word(g, p + 16);
    req.max_results = word(g, p + 20);
    req.flag_filter = word(g, p + 24);
    req.flags = word(g, p + 28);
    uint32_t ints = word(g, p + 32), bins = word(g, p + 40), ids = word(g, p + 48);
    uint32_t int_count = word(g, p + 36);
    req.bin_count = word(g, p + 44);
    req.id_count = word(g, p + 52);
    if (!span(g, ints, int_count, 12) || !span(g, bins, req.bin_count, 16) ||
        !span(g, ids, req.id_count, 2)) return 0;
    // ACI builds penalty bounds in slot 0 (0x218B6C / 0x2190E0).
    // Only remove comparisons. Keep the requested attributes in req.ids.
    const int ignore_penalty = settings_get(SETTING_IGNORE_PENALTY_FILTER);
    for (uint32_t i = 0; i < int_count; ++i, ints += 12) {
        uint16_t id = half(g, ints + 4);
        if (ignore_penalty && id == 0x4c) continue;
        uint32_t out = req.int_count++;
        req.ints[out].op = g.base[ints];
        req.ints[out].id = id;
        req.ints[out].value = word(g, ints + 8);
    }
    for (uint32_t i = 0; i < req.bin_count; ++i, bins += 16) {
        uint32_t addr = word(g, bins + 8), size = word(g, bins + 12);
        if (size > RPCN_PROTO_BIN_MAX || (size && !range(g.size, addr, size))) return 0;
        req.bins[i].op = g.base[bins];
        req.bins[i].id = half(g, bins + 4);
        req.bins[i].bytes = (RpcnProtoBytes){size ? g.base + addr : NULL, size};
    }
    for (uint32_t i = 0; i < req.id_count; ++i, ids += 2) req.ids[i] = half(g, ids);
    int32_t n = api->encode_search(&req, w->data, (uint32_t)w->capacity);
    if (n < 0 || (size_t)n > w->capacity) return 0;
    w->size = (size_t)n;
    return 1;
}

typedef struct { const char* name; unsigned command, event, size; } Operation;

static const Operation operations[] = {
    {"GetServerInfo", SERVER_INFO, 1, 2},
    {"GetWorldInfoList", WORLD_LIST, 2, 2},
    {"GetRoomMemberDataExternalList", EXTERNAL_MEMBERS, 3, 8},
    {"SetRoomDataExternal", SET_EXTERNAL, 4, 32},
    {"GetRoomDataExternalList", EXTERNAL_LIST, 5, 16},
    {"SetUserInfo", SET_USER, 7, 12},
    {"CreateJoinRoom", CREATE_ROOM, 0x101, 112},
    {"JoinRoom", JOIN_ROOM, 0x102, 48},
    {"LeaveRoom", LEAVE_ROOM, 0x103, 32},
    {"SearchRoom", SEARCH_ROOM, 0x106, 56},
    {"SetRoomDataInternal", SET_INTERNAL, 0x109, 48},
    {"GetRoomDataInternal", GET_INTERNAL, 0x10a, 16},
    {"SetRoomMemberDataInternal", SET_MEMBER, 0x10b, 32},
    {"GetRoomMemberDataInternal", GET_MEMBER, 0x10c, 24}
};

static Request* free_request(void)
{
    for (unsigned i = 0; i < MAX_REQUESTS; i++)
        if (!requests[i].used) return &requests[i];
    return NULL;
}

static uint32_t submit(const Operation* op, Guest g, uint32_t p, uint32_t opt, uint32_t out)
{
    if (!range(g.size, p, op->size) || (out && !range(g.size, out, 4)) ||
        (opt && !range(g.size, opt, 16))) return INVALID;
    // Do not let a delayed leave/update mutate a different room after rediscovery.
    if ((op->command == LEAVE_ROOM || op->command == SET_INTERNAL ||
         op->command == SET_MEMBER || op->command == SET_EXTERNAL) &&
        (!context.room || quad(g, p) != context.room)) return 0x80022336;
    if (rpcn_status() != RPCN_ONLINE) {
        if (op->command == LEAVE_ROOM) {
            end_room();
            p2p_reset();
            memset(members_cache, 0, sizeof(members_cache));
        }
        return SIGNED_OUT;
    }
    uint32_t callback = opt ? word(g, opt) : context.request_callback;
    if (!callback) return INVALID;
    Request* req = free_request();
    if (!req) return QUEUE_FULL;
    unsigned command = op->command;
    uint8_t packet[PACKET_CAP];
    memcpy(packet, context.title, 12);
    size_t bytes = 12;
    unsigned server = 0;
    if (command == WORLD_LIST || command == SERVER_INFO) {
        server = half(g, p);
        if (!server) return INVALID;
        write_le(packet + bytes, server, 2);
        bytes += 2;
    } else if (command == EXTERNAL_MEMBERS) {
        write_le(packet + bytes, quad(g, p), 8);
        bytes += 8;
    } else {
        PacketBuffer w = {packet + 16, 0, sizeof(packet) - 16};
        const int enter = command == CREATE_ROOM || command == JOIN_ROOM;
        const RpcnProtoApi* api = rpcn_proto_load();
        if (!api) return SERVER_FAILURE;
        if (enter) {
            if (!encode_enter_request(api, command, &w, g, p)) return INVALID;
        } else if (command == SEARCH_ROOM) {
            if (!encode_search_request(api, &w, g, p)) return INVALID;
        } else if (!encode_room_request(api, command, &w, g, p)) return INVALID;
        write_le(packet + 12, w.size, 4);
        bytes = 16 + w.size;
    }
    RpcnJob* job = NULL;
    if (command != SERVER_INFO) {
        job = rpcn_submit_session(context.generation, command, packet, bytes, REPLY_CAP);
        if (!job) {
            unsigned generation;
            return rpcn_session(&generation) == RPCN_ONLINE && generation == context.generation ?
                   0x80022301 : SIGNED_OUT;
        }
    }
    uint16_t app_id = opt ? half(g, opt + 12) : context.app_request_id;
    uint32_t request_id = (uint32_t)app_id << 16 | (next_request++ & 0xffffu);
    if (!request_id) request_id = next_request++;
    *req = (Request){.used = 1, .command = command, .server = server, .job = job,
        .event = {.callback = callback, .argument = opt ? word(g, opt + 4) : context.request_argument, .context = context.id,
                  .request = request_id, .event = op->event}};
    if (out) PPU_STW(g.base, out, request_id);
    return 0;
}

static uint32_t create_context(Guest g, uint32_t id, uint32_t out)
{
    if (!range(g.size, id, 12) || !range(g.size, out, 2) || g.base[id + 9] ||
        g.base[id + 10] > 99) return INVALID;
    if (context.id) return 0x80022305;
    RpcnProfile profile;
    if (!rpcn_profile(&profile)) return SIGNED_OUT;
    for (unsigned i = 0; i < 9; i++) {
        unsigned c = g.base[id + i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return INVALID;
    }
    memcpy(context.title, g.base + id, 9);
    unsigned index = g.base[id + 10];
    context.title[9] = '_';
    context.title[10] = (char)('0' + index / 10);
    context.title[11] = (char)('0' + index % 10);
    memcpy(context.npid, profile.npid, sizeof(context.npid));
    context.id = next_context++;
    if (!next_context) next_context = 1;
    PPU_STH(g.base, out, context.id);
    return 0;
}

static uint32_t event_data(Guest g, uint32_t key, uint32_t out, uint32_t size, int discard)
{
    for (unsigned i = 0; i < MAX_REQUESTS; i++) {
        Request* req = &requests[i];
        if (!req->used || !req->delivered || !key || req->event.key != key) continue;
        EventData* data = &req->data;
        uint32_t result = data->size;
        if (!discard) {
            if (!out) return result;
            if (size < result) return BUFFER_SMALL;
            if (!range(g.size, out, result) || (uint64_t)out + result > UINT64_C(0x100000000))
                return INVALID;
            memcpy(g.base + out, data->bytes, result);
            for (unsigned j = 0; j < data->count; j++) {
                uint32_t at = data->pointers[j];
                PPU_STW(g.base, out + at, out + PPU_LW(data->bytes, at));
            }
        }
        clear_request(req);
        return discard ? 0 : result;
    }
    return EVENT_MISSING;
}

static uint32_t abort_request(uint32_t id)
{
    for (unsigned i = 0; i < MAX_REQUESTS; i++) {
        Request* req = &requests[i];
        if (!req->used || req->delivered || req->event.request != id) continue;
        if (req->command != SEARCH_ROOM && req->command != WORLD_LIST &&
            req->command != SERVER_INFO && req->command != EXTERNAL_LIST &&
            req->command != EXTERNAL_MEMBERS && req->command != GET_INTERNAL &&
            req->command != GET_MEMBER) return 0x8002233f;
        rpcn_job_release(req->job);
        req->job = NULL;
        req->event.error = ABORTED;
        return 0;
    }
    return REQUEST_MISSING;
}

#define ARG(n) ((uint32_t)ctx->r[n])
static uint32_t matching_call(const char* name, PPUContext* ctx, Guest g)
{
#define IS(x) (!strcmp(name, x))
    if (IS("Init2")) return 0;
    if (IS("CreateContext")) return create_context(g, ARG(4), ARG(6));
    if (!context.id || (uint16_t)ARG(3) != context.id) return CONTEXT_MISSING;
    if (IS("DestroyContext")) { clear_context(); return 0; }
    if (IS("RegisterContextCallback")) {
        context.callback = ARG(4);
        context.argument = ARG(5);
        return 0;
    }
    if (IS("ContextStartAsync")) {
        if (context.started) return 0x80022307;
        return start_discovery();
    }
    if (IS("ContextStop")) {
        rpcn_job_release(context.discovery);
        context.discovery = NULL;
        p2p_reset();
        end_room();
        fprintf(stderr, "[NP2] t=%llu ctx=%u explicit stop\n", GetTickCount64(), context.id);
        context.started = 0;
        context.server_count = 0;
        context.sole_world = 0;
        if (!context.restart) {
            context.context_event = 0x6f03;
            context.context_error = 0;
        }
        context.restart = 0;
        memset(members_cache, 0, sizeof(members_cache));
        for (unsigned i = 0; i < MAX_REQUESTS; i++) clear_request(&requests[i]);
        return 0;
    }
    if (IS("GetEventData")) return event_data(g, ARG(4), ARG(5), ARG(6), 0);
    if (IS("ClearEventData")) return event_data(g, ARG(4), 0, 0, 1);
    if (IS("AbortRequest")) return abort_request(ARG(4));
    if (IS("RegisterRoomEventCallback")) {
        context.room_callback = ARG(4);
        context.room_argument = ARG(5);
        return 0;
    }
    if (IS("SetDefaultRequestOptParam")) {
        uint32_t opt = ARG(4);
        if (!range(g.size, opt, 16)) return INVALID;
        context.request_callback = word(g, opt);
        context.request_argument = word(g, opt + 4);
        context.app_request_id = half(g, opt + 12);
        return 0;
    }
    if (IS("GetRoomMemberDataInternalLocal")) {
        LocalMember* m = cached_member((uint16_t)ARG(5));
        if (!m || !m->id || !context.room || ctx->r[4] != context.room) return 0x80022336;
        uint32_t out = ARG(8), buf = ARG(9);
        if (ARG(7) && (ARG(7) != 1 || !range(g.size, ARG(6), 2) || half(g, ARG(6)) != 0x59))
            return INVALID;
        uint32_t needed = ARG(7) && PPU_LH(m->attribute, 8) ? 24 + m->length : 0;
        if (!out) return needed;
        if (!range(g.size, out, 80)) return INVALID;
        if (needed && (ARG(10) < needed || !range(g.size, buf, needed))) return BUFFER_SMALL;
        memcpy(g.base + out, m->member, 80);
        if (needed) {
            memcpy(g.base + buf, m->attribute, 24);
            memcpy(g.base + buf + 24, m->payload, m->length);
            PPU_STW(g.base, buf + 12, m->length ? buf + 24 : 0);
            PPU_STW(g.base, out + 72, buf);
            PPU_STW(g.base, out + 76, 1);
        }
        return 0;
    }
    if (IS("RegisterSignalingCallback")) {
        context.signal_callback = ARG(4);
        context.signal_argument = ARG(5);
        return 0;
    }
    if (IS("SignalingGetConnectionStatus") || IS("SignalingGetConnectionInfo")) {
        PeerInfo peer = {0};
        int found = context.room && context.room == ctx->r[4] && p2p_info(ARG(5), &peer);
        if (IS("SignalingGetConnectionStatus")) {
            if (!range(g.size, ARG(6), 4) || (ARG(7) && !range(g.size, ARG(7), 4)) ||
                (ARG(8) && !range(g.size, ARG(8), 2))) return INVALID;
            PPU_STW(g.base, ARG(6), peer.status);
            if (ARG(7)) memcpy(g.base + ARG(7), &peer.ip, 4);
            if (ARG(8)) PPU_STH(g.base, ARG(8), peer.port);
            return found ? 0 : 0x8002a80e;
        }
        if (!found || !peer.status) return 0x8002a80e;
        uint32_t out = ARG(7), code = ARG(6);
        if (!range(g.size, out, 36)) return INVALID;
        if (code == 1) PPU_STW(g.base, out, peer.rtt);
        else if (code == 2) PPU_STW(g.base, out, 100000000);
        else if (code == 6) PPU_STW(g.base, out, 0);
        else if (code == 3) {
            memset(g.base + out, 0, 36);
            memcpy(g.base + out, peer.npid, 17);
        } else if (code == 4 || code == 5) {
            memcpy(g.base + out, code == 4 ? &peer.ip : &peer.mapped_ip, 4);
            PPU_STH(g.base, out + 4, code == 4 ? peer.port : peer.mapped_port);
        } else return NOT_SUPPORTED;
        return 0;
    }
    if (context.started != 1) return NOT_STARTED;
    if (IS("GetServerIdListLocal")) {
        uint32_t count = context.server_count;
        if (ARG(5) < count) count = ARG(5);
        if (!ARG(4)) return count;
        if (count && !range(g.size, ARG(4), count * 2)) return INVALID;
        for (uint32_t i = 0; i < count; i++) PPU_STH(g.base, ARG(4) + i * 2, context.servers[i]);
        return count;
    }
    for (unsigned i = 0; i < ARRAYSIZE(operations); i++)
        if (IS(operations[i].name)) return submit(&operations[i], g, ARG(4), ARG(5), ARG(6));
    return NOT_SUPPORTED;
#undef IS
}

int game_matching_hle(const char* name, PPUContext* ctx, uint8_t* base, uint64_t size)
{
    static const char prefix[] = "sceNpMatching2";
    if (!rpcn_enabled() || strncmp(name, prefix, sizeof(prefix) - 1)) return 0;
    AcquireSRWLockExclusive(&lock);
    check_session();
    ctx->r[3] = (uint64_t)(int64_t)(int32_t)matching_call(name + sizeof(prefix) - 1, ctx,
                                                        (Guest){base, size});
    if ((int32_t)ctx->r[3]<0) fprintf(stderr,"[NP2] %s failed %08x.\n",name,(uint32_t)ctx->r[3]);
    ReleaseSRWLockExclusive(&lock);
    return 1;
}

static int room_notification(MatchingEvent* event)
{
    uint8_t packet[65536];
    size_t size;
    unsigned type;
    while (rpcn_room_notification(&type, packet, sizeof(packet), &size)) {
        if (!context.room) continue;
        unsigned prefix = type == 0 ? 0 : 8;
        if (size < prefix + 4 || read_le(packet + prefix, 4) != size - prefix - 4) {
            fprintf(stderr, "[NP2] t=%llu invalid notice length type=%u bytes=%zu\n", GetTickCount64(), type, size);
            continue;
        }
        ByteView msg = {packet + prefix + 4, size - prefix - 4};
        if (type > 4 || (prefix && read_le(packet, 8) != context.room)) continue;
        uint64_t room = context.room;
        Request* req = free_request();
        if (!req) return 0;
        EventData* data = &req->data;
        data->bytes = calloc(1, REPLY_CAP);
        if (!data->bytes) return 0;
        static const unsigned events[] = {0x1101, 0x1102, 0x1104, 0x1106, 0x1107};
        const RpcnProtoApi* api = rpcn_proto_load();
        NoticeTarget target = {.data=data, .type=type};
        int success = api && api->decode_notice(type, room, msg.data, (uint32_t)msg.size,
                                                store_notice, &target);
        if (!success || data->error) {
            fprintf(stderr, "[NP2] t=%llu invalid notice payload type=%u bytes=%zu\n", GetTickCount64(), type, size);
            clear_request(req);
            continue;
        }
        if (type <= 2) {
            fprintf(stderr, "[NP2] t=%llu room=%llu notice=%u cause=%u member=%u\n", GetTickCount64(),
                    room, type, data->bytes[type == 2 ? 0 : 4],
                    type == 2 ? 0 : PPU_LH(data->bytes, PPU_LW(data->bytes, 0) + 56));
            InterlockedExchange(&solo_sortie, 0);
        }
        uint32_t record = PPU_LW(data->bytes, 0);
        if (type == 0 || type == 4) cache_member(data->bytes, record);
        if (type == 3) {
            observe_room(GET_INTERNAL, data->bytes, record);
            cache_room(data->bytes, record);
        }
        if (type == 0) {
            if (target.endpoint.port)
                p2p_join(PPU_LH(data->bytes, record + 56), (char*)data->bytes + record + 4,
                         target.endpoint.ip, target.endpoint.port);
        }
        if (type == 1) {
            uint16_t id = PPU_LH(data->bytes, record + 56);
            LocalMember* m = cached_member(id);
            if (m) m->id = 0;
            p2p_leave(id);
        }
        if (type == 2) { end_room(); p2p_reset(); }
        if (!context.room_callback) { clear_request(req); continue; }
        uint32_t key = next_key++;
        if (!next_key) next_key = 1;
        req->used = req->delivered = 1;
        req->event = (MatchingEvent){.callback = context.room_callback,
            .argument = context.room_argument, .context = context.id,
            .room = room, .event = events[type], .key = key, .size = data->size};
        *event = req->event;
        return 1;
    }
    return 0;
}

int game_matching_poll(MatchingEvent* event)
{
    AcquireSRWLockExclusive(&lock);
    check_session();
    if (!context.context_event && context.restart && rpcn_status() == RPCN_ONLINE) {
        uint32_t error = start_discovery();
        if (error) {
            context.restart = 0;
            context.context_event = 0x6f01;
            context.context_error = error;
        }
    }
    if (!context.context_event && context.discovery) finish_discovery(0);
    if (context.context_event) {
        *event = (MatchingEvent){.callback = context.callback, .argument = context.argument,
            .context = context.id, .event = context.context_event,
            .error = context.context_error};
        context.context_event = 0;
        ReleaseSRWLockExclusive(&lock);
        return 1;
    }
    for (unsigned i = 0; i < MAX_REQUESTS; i++) {
        Request* req = &requests[i];
        if (!req->used || req->delivered) continue;
        const uint8_t local_reply[] = {0};
        const uint8_t* reply = local_reply;
        size_t size = sizeof(local_reply);
        if (req->job && !rpcn_job_result(req->job, 0, &reply, &size)) continue;
        if (!req->event.error) req->event.error = decode_reply(req, reply, size);
        if (req->command == SEARCH_ROOM && !req->event.error)
            fprintf(stderr, "[NP2] Search returned %u room(s).\n", PPU_LW(req->data.bytes, 8));
        if (req->command == JOIN_ROOM && req->event.error)
            fprintf(stderr, "[NP2] Join failed 0x%08x.\n", req->event.error);
        rpcn_job_release(req->job);
        req->job = NULL;
        if (!req->event.error && req->data.size) {
            if (req->command == CREATE_ROOM || req->command == JOIN_ROOM) {
                uint32_t at = PPU_LW(req->data.bytes, 0);
                observe_room(req->command, req->data.bytes, at);
                if (req->command == CREATE_ROOM && context.room) p2p_host_room();
                fprintf(stderr, "[NP2] %s room %llu (%u members).\n",
                        req->command == JOIN_ROOM ? "Joined" : "Created",
                        (unsigned long long)context.room, PPU_LW(req->data.bytes, at + 40));
            } else if (req->command == GET_INTERNAL) {
                observe_room(GET_INTERNAL, req->data.bytes, PPU_LW(req->data.bytes, 0));
            } else if (req->command == LEAVE_ROOM) { end_room(); p2p_reset(); }
            req->event.key = next_key++;
            if (!next_key) next_key = 1;
            req->event.size = req->data.size;
        }
        req->delivered = 1;
        *event = req->event;
        if (!req->event.key) clear_request(req);
        ReleaseSRWLockExclusive(&lock);
        return 1;
    }
    int ready = context.started == 1 && room_notification(event);
    if (!ready && context.room && context.signal_callback) {
        uint16_t member;
        uint32_t error;
        int code = p2p_event(&member, &error);
        if (code) {
            fprintf(stderr, "[P2P] Member %u event 0x%04x error 0x%08x.\n", member, code, error);
            *event = (MatchingEvent){.callback = context.signal_callback,
                .argument = context.signal_argument, .context = context.id, .room = context.room,
                .member = member, .event = code, .error = error};
            ready = 1;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return ready;
}
