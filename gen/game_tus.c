#include "game_tus.h"
#include "rpcn.h"
#include "rpcn_proto.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SET_VARIABLES = 38, GET_VARIABLES = 39, ADD_VARIABLE = 42,
    SET_DATA = 45, GET_DATA = 46,
    COMM_ID_SIZE = 12, NP_ID_SIZE = 36, MAX_CONTEXTS = 32, MAX_SLOTS = 64,
    DATA_MAX = 1024 * 1024, INFO_MAX = 384, INFO_SIZE = 392,
    DATA_STATUS_SIZE = 488, VARIABLE_SIZE = 120,
    INVALID = 0x8002a104u, NO_LOGIN = 0x8002a106u, TOO_MANY = 0x8002a107u,
    ABORTED = 0x8002a109u, BAD_REPLY = 0x8002a10bu, TOO_LARGE = 0x8002a10cu,
    NETWORK_ERROR = 0x8002a10fu, OUT_OF_MEMORY = 0x8002a103u,
    INVALID_ID = 0x8002a1a3u, BUSY = 0x8002a1aau,
    FORBIDDEN = 0x8002a406u, SERVER_ERROR = 0x8002a407u,
    USER_MISSING = 0x8002a42bu, DATA_MISSING = 0x8002a44au, CONFLICT = 0x8002a473u
};

_Static_assert(SET_VARIABLES == RPCN_TUS_SET_VARS && GET_VARIABLES == RPCN_TUS_GET_VARS &&
               ADD_VARIABLE == RPCN_TUS_ADD && SET_DATA == RPCN_TUS_SET_DATA &&
               GET_DATA == RPCN_TUS_GET_DATA && DATA_MAX == RPCN_TUS_DATA_MAX &&
               INFO_MAX == RPCN_TUS_INFO_MAX && MAX_SLOTS == RPCN_TUS_SLOTS, "TUS ABI");

typedef struct { const uint8_t* data; size_t size; } Bytes;

typedef struct {
    Bytes owner, author, info;
    uint64_t has_data, timestamp, value, old_value;
} Status;

typedef struct {
    uint32_t id;
    char comm_id[COMM_ID_SIZE];
} Title;

typedef struct {
    uint32_t id, title;
    unsigned command;
    uint32_t slot, result, out, data_out, capacity, count;
    uint64_t variable_delta;
    char npid[RPCN_NPID_SIZE];
    RpcnJob* job;
    Status read_status;
    uint8_t* read_storage;
    Bytes read_remaining;
    uint32_t read_size;
    uint8_t* upload;
    uint32_t upload_size, uploaded, upload_slot;
    char upload_npid[RPCN_NPID_SIZE];
} Transaction;

static SRWLOCK tus_lock = SRWLOCK_INIT;
static Title titles[MAX_CONTEXTS];
static Transaction transactions[MAX_CONTEXTS];
static uint32_t next_id = 1;

/* RPCN 34 uses a 12-byte communication ID followed by a sized protobuf. */
static int valid_npid(Bytes id)
{
    if (!id.size || id.size >= RPCN_NPID_SIZE) return 0;
    for (size_t i = 0; i < id.size; i++) {
        unsigned c = id.data[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int read_npid(uint8_t* base, uint64_t size, uint32_t addr, char* npid)
{
    if (!addr || (uint64_t)addr + NP_ID_SIZE > size) return 0;
    const uint8_t* end = memchr(base + addr, 0, RPCN_NPID_SIZE);
    if (!end) return 0;
    Bytes value = {base + addr, (size_t)(end - (base + addr))};
    if (!valid_npid(value)) return 0;
    memcpy(npid, value.data, value.size + 1);
    return 1;
}

static int guest_range(uint64_t size, uint32_t addr, uint32_t length)
{
    return addr && (uint64_t)addr + length <= size;
}

static Title* find_title(uint32_t id)
{
    if (id) {
        for (size_t i = 0; i < ARRAYSIZE(titles); i++)
            if (titles[i].id == id) return &titles[i];
    }
    return NULL;
}

static Transaction* find_transaction(uint32_t id)
{
    if (id) {
        for (size_t i = 0; i < ARRAYSIZE(transactions); i++)
            if (transactions[i].id == id) return &transactions[i];
    }
    return NULL;
}

static void release_reply(Transaction* tx)
{
    rpcn_job_release(tx->job);
    tx->job = NULL;
    free(tx->read_storage);
    tx->read_storage = NULL;
    tx->read_remaining = (Bytes){0};
    tx->read_status = (Status){0};
}

static void clear_work(Transaction* tx)
{
    release_reply(tx);
    free(tx->upload);
    tx->upload = NULL;
    tx->uploaded = 0;
}

static uint32_t create_title(uint8_t* base, uint64_t size, uint32_t addr)
{
    if (!guest_range(size, addr, COMM_ID_SIZE) || base[addr + 9] || base[addr + 10] > 99)
        return INVALID;
    char comm_id[COMM_ID_SIZE];
    for (size_t i = 0; i < 9; i++) {
        unsigned c = base[addr + i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return INVALID;
        comm_id[i] = (char)c;
    }
    unsigned suffix = base[addr + 10];
    comm_id[9] = '_';
    comm_id[10] = (char)('0' + suffix / 10);
    comm_id[11] = (char)('0' + suffix % 10);
    for (size_t i = 0; i < ARRAYSIZE(titles); i++) {
        if (!titles[i].id) {
            titles[i].id = next_id++;
            memcpy(titles[i].comm_id, comm_id, sizeof(comm_id));
            return titles[i].id;
        }
    }
    return TOO_MANY;
}

static uint32_t create_transaction(uint32_t title)
{
    if (!find_title(title)) return INVALID_ID;
    for (size_t i = 0; i < ARRAYSIZE(transactions); i++) {
        if (!transactions[i].id) {
            transactions[i] = (Transaction){.id = next_id++, .title = title};
            return transactions[i].id;
        }
    }
    return TOO_MANY;
}

static uint32_t destroy_title(uint32_t id)
{
    Title* title = find_title(id);
    if (!title) return INVALID_ID;
    for (size_t i = 0; i < ARRAYSIZE(transactions); i++)
        if (transactions[i].title == id && transactions[i].id) return 0x8002a108u;
    title->id = 0;
    return 0;
}

static RpcnProtoBytes tus_id(const char* id)
{
    return (RpcnProtoBytes){(const uint8_t*)id, (uint32_t)strlen(id)};
}

static int encode_payload(unsigned cmd, const RpcnProtoTusRequest* r, uint8_t* packet, uint32_t capacity)
{
    uint8_t* payload = packet + COMM_ID_SIZE + 4;
    const RpcnProtoApi* api = rpcn_proto_load();
    return api ? api->encode_tus(cmd, r, payload, capacity - COMM_ID_SIZE - 4) : -1;
}

static int read_options(uint8_t* base, uint64_t size, uint32_t ptr, uint32_t* date, char* author)
{
    if (!ptr) return 1;
    if (!guest_range(size, ptr, 12) || PPU_LW(base, ptr) != 12) return 0;
    *date = PPU_LW(base, ptr + 4);
    uint32_t author_ptr = PPU_LW(base, ptr + 8);
    return (!*date || guest_range(size, *date, 8)) &&
           (!author_ptr || read_npid(base, size, author_ptr, author));
}

static uint32_t queue_request(Transaction* tx, uint8_t* packet, size_t payload_size)
{
    const Title* title = find_title(tx->title);
    memcpy(packet, title->comm_id, COMM_ID_SIZE);
    for (unsigned i = 0; i < 4; i++)
        packet[COMM_ID_SIZE + i] = (uint8_t)(payload_size >> (i * 8));
    size_t capacity = tx->command == GET_DATA ? DATA_MAX + 512 : MAX_SLOTS * 96;
    tx->job = rpcn_submit(tx->command, packet, COMM_ID_SIZE + 4 + payload_size, capacity);
    tx->result = tx->job ? BUSY : (rpcn_status() == RPCN_ONLINE ? OUT_OF_MEMORY : NO_LOGIN);
    return tx->job ? 0 : tx->result;
}

static void write_status(uint8_t* base, uint32_t out, uint32_t size, const Status* status)
{
    memset(base + out, 0, size);
    memcpy(base + out, status->owner.data, status->owner.size);
    if (!status->has_data) return;
    PPU_STW(base, out + 36, 1);
    PPU_STD(base, out + 40, status->timestamp);
    uint32_t author_offset = size == VARIABLE_SIZE ? 52 : 48;
    memcpy(base + out + author_offset, status->author.data, status->author.size);
    if (size == VARIABLE_SIZE) {
        PPU_STD(base, out + 88, status->value);
        PPU_STD(base, out + 96, status->old_value);
    } else {
        PPU_STW(base, out + 96, (uint32_t)status->info.size);
        if (status->info.size)
            memcpy(base + out + 104, status->info.data, status->info.size);
    }
}

static uint32_t copy_read_data(Transaction* tx, uint8_t* base)
{
    write_status(base, tx->out, DATA_STATUS_SIZE, &tx->read_status);
    if (!tx->read_status.has_data) return DATA_MISSING;
    PPU_STW(base, tx->out + 84, tx->data_out);
    PPU_STW(base, tx->out + 88, tx->read_size);
    uint32_t copied = tx->capacity < tx->read_remaining.size ?
                      tx->capacity : (uint32_t)tx->read_remaining.size;
    if (copied) {
        memcpy(base + tx->data_out, tx->read_remaining.data, copied);
        tx->read_remaining.data += copied;
        tx->read_remaining.size -= copied;
    }
    return copied;
}

typedef struct {
    Transaction* tx;
    uint8_t* base;
    uint32_t result;
} TusOutput;

static int32_t __cdecl receive_tus(void* opaque, const RpcnProtoTusResult* rows, uint32_t count)
{
    TusOutput* out = opaque;
    Transaction* tx = out->tx;
    const int data = tx->command == GET_DATA;
    if (!rows || count != (data ? 1 : tx->count) || !count || count > MAX_SLOTS) return 0;
    Status vars[MAX_SLOTS] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        const RpcnProtoTusResult* row = &rows[i];
        Status* s = &vars[i];
        s->owner = (Bytes){row->owner.data, row->owner.size};
        s->author = (Bytes){row->author.data, row->author.size};
        s->info = (Bytes){row->info.data, row->info.size};
        s->has_data = row->present;
        s->timestamp = row->timestamp;
        s->value = (uint64_t)row->value;
        s->old_value = (uint64_t)row->old_value;
        if (!valid_npid(s->owner) || (s->has_data && !valid_npid(s->author)) ||
            s->info.size > INFO_MAX) return 0;
    }
    if (data) {
        if (rows->data.size > DATA_MAX || !!rows->data.size != !!vars->has_data) return 0;
        // Neither the parsed message nor the RPCN job is needed after this
        // callback. Keep a single transaction-owned copy for subsequent reads.
        size_t author_size = vars->has_data ? vars->author.size : 0;
        uint8_t* p = malloc(vars->owner.size + author_size + vars->info.size + rows->data.size);
        if (!p) { out->result = OUT_OF_MEMORY; return 0; }
        tx->read_storage = p;
        memcpy(p, vars->owner.data, vars->owner.size);
        vars->owner.data = p;
        p += vars->owner.size;
        if (author_size) memcpy(p, vars->author.data, author_size);
        vars->author = (Bytes){p, author_size};
        p += author_size;
        if (vars->info.size) memcpy(p, vars->info.data, vars->info.size);
        vars->info.data = p;
        p += vars->info.size;
        if (rows->data.size) memcpy(p, rows->data.data, rows->data.size);
        tx->read_status = *vars;
        tx->read_size = rows->data.size;
        tx->read_remaining = (Bytes){p, tx->read_size};
        out->result = copy_read_data(tx, out->base);
    } else {
        if (tx->command == ADD_VARIABLE && vars->has_data && vars->old_value == vars->value)
            vars->old_value = vars->value - tx->variable_delta;
        for (uint32_t i = 0; i < count; ++i)
            write_status(out->base, tx->out + i * VARIABLE_SIZE, VARIABLE_SIZE, &vars[i]);
        out->result = tx->command == ADD_VARIABLE ? 0 : count;
    }
    return 1;
}

static uint32_t handle_reply(Transaction* tx, const uint8_t* reply, size_t size, uint8_t* base)
{
    if (!reply) return NETWORK_ERROR;
    if (!size) return BAD_REPLY;
    switch (reply[0]) {
    case 0: break;
    case 3: return INVALID;
    case 23: return FORBIDDEN;
    case 24: return SERVER_ERROR;
    case 26: return USER_MISSING;
    case 32: return CONFLICT;
    default: return BAD_REPLY;
    }
    if (tx->command == SET_DATA || tx->command == SET_VARIABLES)
        return size == 1 ? 0 : BAD_REPLY;
    if (size < 5) return BAD_REPLY;
    uint32_t length = (uint32_t)reply[1] | (uint32_t)reply[2] << 8 |
                      (uint32_t)reply[3] << 16 | (uint32_t)reply[4] << 24;
    if (length != size - 5) return BAD_REPLY;
    const RpcnProtoApi* api = rpcn_proto_load();
    if (!api) return NETWORK_ERROR;
    TusOutput out = {tx, base, BAD_REPLY};
    uint32_t count = tx->command == GET_DATA ? 1 : tx->count;
    if (!api->decode_tus(tx->command, reply + 5, length, count, receive_tus, &out))
        return out.result == OUT_OF_MEMORY ? OUT_OF_MEMORY : BAD_REPLY;
    return out.result;
}

static int finish_request(Transaction* tx, uint8_t* base, int wait)
{
    if (!tx->job || tx->result != BUSY) return 1;
    const uint8_t* reply;
    size_t size;
    if (!rpcn_job_result(tx->job, wait, &reply, &size)) return 0;
    tx->result = handle_reply(tx, reply, size, base);
    if (tx->command == GET_DATA || tx->command == SET_DATA)
        fprintf(stderr, "[TUS] %s slot %u result=0x%08x\n",
                tx->command == GET_DATA ? "Read" : "Write", tx->slot, tx->result);
    if (tx->result & 0x80000000u || !tx->read_remaining.size) release_reply(tx);
    else {
        rpcn_job_release(tx->job);
        tx->job = NULL;
    }
    return 1;
}

/* OEL layout, rooted beside the executable instead of RPCS3's title directory.
   Both the target NP ID and the communication ID have already been validated. */
static int tus_directory(const Transaction* tx, wchar_t* dir)
{
    const Title* title = find_title(tx->title);
    if (!title || memcmp(title->comm_id, "NPWR04428_00", COMM_ID_SIZE)) return 0;
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    wchar_t* tail = wcsrchr(dir, L'\\');
    if (!tail || tail - dir + 5 + RPCN_NPID_SIZE > MAX_PATH) return 0;
    wcscpy(tail, L"\\tus");
    if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return 0;
    swprintf(tail + 4, MAX_PATH - (tail + 4 - dir), L"\\%hs", tx->npid);
    return CreateDirectoryW(dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static int backup_data(const Transaction* tx)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    if (!tus_directory(tx, dir) || wcslen(dir) + 10 > MAX_PATH) return 0;
    wcscat(dir, L"\\backups");
    if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return 0;
    SYSTEMTIME t;
    GetLocalTime(&t);
    for (unsigned i = 0; i < 1000; ++i) {
        wchar_t suffix[8] = L"";
        if (i) swprintf(suffix, ARRAYSIZE(suffix), L"_%03u", i);
        int n = swprintf(path, MAX_PATH, L"%ls\\%04u-%02u-%02u_%02u%02u%02u%ls_NPWR04428_00_%020u.tdt",
                         dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                         suffix, tx->slot);
        if (n < 0 || n >= MAX_PATH) return 0;
        HANDLE f = CreateFileW(path, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            return 0;
        }
        DWORD written;
        int ok = WriteFile(f, tx->upload, tx->upload_size, &written, NULL) && written == tx->upload_size;
        if (!ok) {
            FILE_DISPOSITION_INFO discard = {TRUE};
            SetFileInformationByHandle(f, FileDispositionInfo, &discard, sizeof(discard));
        }
        return CloseHandle(f) && ok;
    }
    return 0;
}

/* Only consume a restore after successfully reading the entire file.
   Keep remaining bytes in the normal transaction for subsequent chunks. */
static int restore_data(Transaction* tx)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    if (!tus_directory(tx, dir)) return 0;
    int n = swprintf(path, MAX_PATH, L"%ls\\%020u.tdt.restore", dir, tx->slot);
    if (n < 0 || n >= MAX_PATH) return 0;
    HANDLE f = CreateFileW(path, GENERIC_READ | DELETE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND)
            fprintf(stderr, "[TUS] Cannot open restore slot %u, using RPCN\n", tx->slot);
        return 0;
    }
    LARGE_INTEGER length;
    DWORD got;
    uint8_t* data = NULL;
    FILE_DISPOSITION_INFO consume = {TRUE};
    if (!GetFileSizeEx(f, &length) || length.QuadPart < 0 || length.QuadPart > DATA_MAX ||
        (length.LowPart && (!(data = malloc(length.LowPart)) ||
         !ReadFile(f, data, length.LowPart, &got, NULL) || got != length.LowPart)) ||
        !SetFileInformationByHandle(f, FileDispositionInfo, &consume, sizeof(consume))) {
        CloseHandle(f);
        free(data);
        fprintf(stderr, "[TUS] Restore failed slot %u, using RPCN\n", tx->slot);
        return 0;
    }
    CloseHandle(f);
    Bytes owner = {(const uint8_t*)tx->npid, strlen(tx->npid)};
    tx->read_status = (Status){.owner=owner, .author=owner, .has_data=length.LowPart != 0};
    tx->read_storage = data;
    tx->read_remaining = (Bytes){data, length.LowPart};
    tx->read_size = length.LowPart;
    fprintf(stderr, "[TUS] Restored slot %u (%u bytes)\n", tx->slot, tx->read_size);
    return 1;
}

#define ARG(n) ((uint32_t)ctx->r[n])

static uint32_t get_data(Transaction* tx, PPUContext* ctx, uint8_t* base, uint64_t size,
                         const char* npid)
{
    if (ARG(7) != DATA_STATUS_SIZE || !guest_range(size, ARG(6), DATA_STATUS_SIZE) ||
        (ARG(9) && !guest_range(size, ARG(8), ARG(9))) || ARG(10)) return INVALID;
    int continue_read = tx->read_remaining.size && tx->slot == ARG(5) &&
                        !strcmp(tx->npid, npid);
    tx->out = ARG(6);
    tx->data_out = ARG(8);
    tx->capacity = ARG(9);
    if (!continue_read) {
        clear_work(tx);
        tx->command = GET_DATA;
        tx->slot = ARG(5);
        strcpy(tx->npid, npid);
    }
    if (continue_read || restore_data(tx)) {
        tx->result = copy_read_data(tx, base);
        if (!tx->read_remaining.size) release_reply(tx);
        return 0;
    }
    uint8_t packet[64];
    RpcnProtoTusRequest r = {.user=tus_id(npid), .count=1, .slots={tx->slot}};
    int n = encode_payload(GET_DATA, &r, packet, sizeof(packet));
    return n < 0 ? INVALID : queue_request(tx, packet, n);
}

static uint32_t set_data(Transaction* tx, PPUContext* ctx, uint8_t* base, uint64_t size,
                         const char* npid)
{
    uint32_t total = ARG(6), chunk = ARG(7), info = ARG(9), info_length = 0, date = 0;
    uint64_t option_addr = (uint64_t)ARG(1) + 112;
    char author[RPCN_NPID_SIZE] = {0};
    if (total > DATA_MAX) return TOO_LARGE;
    if (!chunk || chunk > total || !guest_range(size, ARG(8), chunk) ||
        option_addr + 8 > size) return INVALID;
    if (info && (ARG(10) != INFO_SIZE || !guest_range(size, info, INFO_SIZE) ||
                 (info_length = PPU_LW(base, info)) > INFO_MAX)) return INVALID;
    if (!read_options(base, size, (uint32_t)PPU_LD(base, (uint32_t)option_addr), &date, author))
        return INVALID;
    if (tx->upload && (tx->upload_size != total || tx->upload_slot != ARG(5) ||
                       strcmp(tx->upload_npid, npid) || chunk > total - tx->uploaded))
        return INVALID;
    release_reply(tx);
    if (!tx->upload) {
        tx->upload = malloc(total);
        if (!tx->upload) return OUT_OF_MEMORY;
        tx->upload_size = total;
        tx->upload_slot = ARG(5);
        strcpy(tx->upload_npid, npid);
    }
    memcpy(tx->upload + tx->uploaded, base + ARG(8), chunk);
    tx->uploaded += chunk;
    tx->result = 0;
    if (tx->uploaded < total) return 0;
    uint8_t* packet = malloc((size_t)total + INFO_MAX + 128);
    if (!packet) {
        clear_work(tx);
        return OUT_OF_MEMORY;
    }
    tx->command = SET_DATA;
    tx->slot = ARG(5);
    RpcnProtoTusRequest r = {.user=tus_id(npid), .count=1, .slots={tx->slot},
        .data={tx->upload,total}, .info={info_length ? base + info + 8 : NULL,info_length},
        .author=tus_id(author), .has_date=!!date, .date=date ? PPU_LD(base,date) : 0};
    int n = encode_payload(SET_DATA, &r, packet, total + INFO_MAX + 128);
    if (n >= 0) {
        strcpy(tx->npid, npid);
        fprintf(stderr, "[TUS] Backup %s slot %u (%u bytes)\n",
                backup_data(tx) ? "saved" : "failed", tx->slot, total);
    }
    clear_work(tx);
    uint32_t result = n < 0 ? INVALID : queue_request(tx, packet, n);
    free(packet);
    return result;
}

static uint32_t variables(Transaction* tx, PPUContext* ctx, uint8_t* base, uint64_t size,
                          unsigned command, const char* npid)
{
    uint8_t packet[COMM_ID_SIZE + 4 + 64 + MAX_SLOTS * 17];
    RpcnProtoTusRequest r = {.user=tus_id(npid)};
    char author[RPCN_NPID_SIZE] = {0};
    uint32_t out = 0, count = 1;
    if (command == ADD_VARIABLE) {
        out = ARG(7);
        uint32_t date = 0;
        if ((int32_t)ARG(5) < 0 || ARG(8) != VARIABLE_SIZE ||
            !guest_range(size, out, VARIABLE_SIZE) ||
            !read_options(base, size, ARG(9), &date, author)) return INVALID;
        r.slots[0] = ARG(5);
        r.values[0] = (int64_t)ctx->r[6];
        r.has_date = !!date;
        r.date = date ? PPU_LD(base,date) : 0;
        r.author = tus_id(author);
    } else {
        count = command == GET_VARIABLES ? ARG(8) : ARG(7);
        if (!count || count > MAX_SLOTS || !guest_range(size, ARG(5), count * 4))
            return INVALID;
        if (command == GET_VARIABLES) {
            out = ARG(6);
            if (ARG(7) != count * VARIABLE_SIZE || ARG(9) ||
                !guest_range(size, out, count * VARIABLE_SIZE)) return INVALID;
        } else if (ARG(8) || !guest_range(size, ARG(6), count * 8)) {
            return INVALID;
        }
        for (uint32_t i = 0; i < count; i++) {
            uint32_t slot = PPU_LW(base, ARG(5) + i * 4);
            if ((int32_t)slot < 0) return INVALID;
            r.slots[i] = slot;
            if (command == SET_VARIABLES)
                r.values[i] = (int64_t)PPU_LD(base, ARG(6) + i * 8);
        }
    }
    r.count = count;
    int n = encode_payload(command, &r, packet, sizeof(packet));
    if (n < 0) return INVALID;
    clear_work(tx);
    tx->command = command;
    tx->count = count;
    tx->out = out;
    tx->variable_delta = command == ADD_VARIABLE ? ctx->r[6] : 0;
    return queue_request(tx, packet, n);
}

static uint32_t tus_operation(const char* name, PPUContext* ctx, uint8_t* base, uint64_t size)
{
#define IS(suffix) (!strcmp(name, "sceNpTus" suffix))
    if (IS("Init")) return 0;
    if (IS("Term")) {
        for (size_t i = 0; i < ARRAYSIZE(transactions); i++) clear_work(&transactions[i]);
        memset(transactions, 0, sizeof(transactions));
        memset(titles, 0, sizeof(titles));
        return 0;
    }
    if (IS("CreateTitleCtx")) return create_title(base, size, ARG(3));
    if (IS("DestroyTitleCtx")) return destroy_title(ARG(3));
    if (IS("CreateTransactionCtx")) return create_transaction(ARG(3));

    Transaction* tx = find_transaction(ARG(3));
    if (!tx) return INVALID_ID;
    if (IS("DestroyTransactionCtx") || IS("AbortTransaction")) {
        clear_work(tx);
        if (IS("DestroyTransactionCtx")) tx->id = 0;
        else tx->result = ABORTED;
        return 0;
    }
    if (IS("WaitAsync") || IS("PollAsync")) {
        if (!guest_range(size, ARG(4), 4)) return INVALID;
        if (!finish_request(tx, base, IS("WaitAsync"))) return 1;
        PPU_STW(base, ARG(4), tx->result);
        return 0;
    }
    if (tx->job && tx->result == BUSY) return BUSY;
    char npid[RPCN_NPID_SIZE];
    if (!read_npid(base, size, ARG(4), npid)) return INVALID;
    if (rpcn_status() != RPCN_ONLINE) return NO_LOGIN;

    uint32_t result;
    if (IS("GetData") || IS("GetDataAsync")) {
        if ((int32_t)ARG(5) < 0) return INVALID;
        result = get_data(tx, ctx, base, size, npid);
    } else if (IS("SetData") || IS("SetDataAsync")) {
        if ((int32_t)ARG(5) < 0) return INVALID;
        result = set_data(tx, ctx, base, size, npid);
    } else if (IS("GetMultiSlotVariableAsync")) {
        result = variables(tx, ctx, base, size, GET_VARIABLES, npid);
    } else if (IS("SetMultiSlotVariableAsync")) {
        result = variables(tx, ctx, base, size, SET_VARIABLES, npid);
    } else if (IS("AddAndGetVariableAsync")) {
        result = variables(tx, ctx, base, size, ADD_VARIABLE, npid);
    } else {
        return INVALID;
    }
    if (result || !(IS("SetData") || IS("GetData"))) return result;
    finish_request(tx, base, 1);
    return tx->result;
#undef IS
}

int game_tus_hle(const char* name, PPUContext* ctx, uint8_t* base, uint64_t size)
{
    if (!rpcn_enabled() || !rpcn_game_server_url()) return 0;
    AcquireSRWLockExclusive(&tus_lock);
    ctx->r[3] = (uint64_t)(int64_t)(int32_t)tus_operation(name, ctx, base, size);
    ReleaseSRWLockExclusive(&tus_lock);
    return 1;
}
