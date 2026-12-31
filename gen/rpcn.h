#ifndef ACI_RPCN_H
#define ACI_RPCN_H

#include <stddef.h>
#include <stdint.h>

enum RpcnStatus { RPCN_DISABLED, RPCN_CONNECTING, RPCN_ONLINE, RPCN_FAILED, RPCN_RECONNECTING };
enum RpcnTssResult {
    RPCN_TSS_OK = 0,
    RPCN_TSS_NOT_FOUND = 1,
    RPCN_TSS_NOT_MODIFIED = 2,
    RPCN_TSS_UNSUPPORTED = 3,
    RPCN_TSS_ERROR = 4
};
enum { RPCN_NPID_SIZE = 17, RPCN_NAME_SIZE = 49, RPCN_AVATAR_SIZE = 128,
       RPCN_COOKIE_MAX = 1024, RPCN_TICKET_MAX = 4096 };

typedef struct {
    char npid[RPCN_NPID_SIZE];
    char name[RPCN_NAME_SIZE];
    char avatar[RPCN_AVATAR_SIZE];
} RpcnProfile;

int rpcn_enabled(void);
void rpcn_start(void);
enum RpcnStatus rpcn_status(void);
int rpcn_profile(RpcnProfile* profile);
uint64_t rpcn_network_time(void);
int rpcn_request_ticket(const char* service, const void* cookie, size_t size);
int rpcn_ticket_result(int32_t* result);
uint32_t rpcn_get_ticket(void* data, uint32_t capacity);
enum RpcnTssResult rpcn_get_tss(const char comm_id[12], int32_t slot, uint64_t timestamp,
                                uint8_t** data, uint32_t* size, uint64_t* mtime);
enum RpcnTssResult rpcn_http_tss(const char comm_id[12], int32_t slot,
                                 uint8_t** data, uint32_t* size, uint64_t* mtime);

typedef struct RpcnJob RpcnJob;
RpcnJob* rpcn_submit(unsigned command, const void* body, size_t size, size_t reply_capacity);
int rpcn_job_result(RpcnJob* job, int wait, const unsigned char** reply, size_t* size);
void rpcn_job_release(RpcnJob* job);
int rpcn_room_notification(unsigned* type, void* bytes, size_t capacity, size_t* size);

#endif
