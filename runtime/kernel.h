/* kernel.h - our replacement for the Horizon kernel (memory, threads, sync, handles, SVCs, IPC). */
#pragma once
#include <windows.h>
#include <stdio.h>
#include "rt_table.h"

/* ---------------------------------------------------------------- guest address space */
#define GUEST_RESERVE      0x8000000000ULL     /* 512 GB: the Switch 39-bit address space (reserved, not committed) */
#include "gamever.h"
#define ADDR_SPACE_BASE    0x0008000000ULL
#define ADDR_SPACE_SIZE    (GUEST_RESERVE - ADDR_SPACE_BASE)
#define TLS_BASE           GV_TLS_BASE     /* 0x200 bytes per thread */
#define TLS_SIZE           0x0000400000ULL
#define STACK_REGION_BASE  GV_STACK_BASE
#define STACK_REGION_SIZE  GV_STACK_SIZE
#define HEAP_REGION_BASE   0x0020000000ULL
#define HEAP_REGION_SIZE   0x0180000000ULL
#define ALIAS_REGION_BASE  0x0800000000ULL
#define ALIAS_REGION_SIZE  0x1000000000ULL     /* 64 GB like a 39-bit Horizon process; nn::os VAMM lives here */
#define KMAP_REGION_BASE   0x4000000000ULL     /* kernel-chosen mappings (shared memory etc.) */
#define TOTAL_MEMORY       0x00CD500000ULL     /* what an application sees on a 4 GB Switch */
#define MAIN_STACK_SIZE    0x0000100000ULL     /* from main.npdm */

/* MemoryState low byte (svcQueryMemory "type") */
enum { MT_FREE = 0, MT_CODE_STATIC = 3, MT_CODE_MUTABLE = 4, MT_HEAP = 5, MT_SHARED = 6, MT_ALIAS = 7,
       MT_STACK = 0xB, MT_TLS = 0xC, MT_TRANSFER = 0xE, MT_ALIAS_CODE = 0x10 };
enum { PERM_NONE = 0, PERM_R = 1, PERM_RW = 3, PERM_RX = 5 };

/* ---------------------------------------------------------------- results */
#define R_OK                 0
#define R_TIMEOUT            0xEA01
#define R_CANCELLED          0xEC01
#define R_INVALID_HANDLE     0xE401
#define R_INVALID_ADDRESS    0xCC01
#define R_INVALID_SIZE       0xCA01
#define R_INVALID_STATE      0xFA01   /* kernel desc 125 */
#define R_NOT_FOUND          0xF201
#define R_INVALID_ENUM       0xF001
#define R_SESSION_CLOSED     0xF601
#define R_OUT_OF_RANGE       0xEE01   /* kernel desc 119 */

/* ---------------------------------------------------------------- handles / objects */
typedef enum { OBJ_NONE, OBJ_THREAD, OBJ_EVENT, OBJ_SESSION, OBJ_SHMEM, OBJ_TRANSFER, OBJ_PROCESS, OBJ_RESLIMIT } ObjType;

typedef struct KThread {
    Ctx ctx;
    uint64_t entry, arg, stack_top, tls;
    int32_t prio, core;          /* core = ideal core (what GetCurrentProcessorNumber reports) */
    uint64_t core_mask;
    volatile LONG64 st_waits, st_wakes;   /* WaitForAddress calls / wake-ups (THREADS) */          /* affinity mask set by CreateThread / SetThreadCoreMask */
    uint64_t id;
    HANDLE host, done_event, wake_event, cancel_event;
    volatile LONG cancelled;
    /* arbitration */
    uint64_t wait_addr, wait_key; uint32_t wait_tag; int waiting_on; /* 0 none, 1 mutex, 2 condvar, 3 address */
    struct KThread *next_waiter;
    volatile LONG woke, wake_result;
    char name[32];
    Ctx *active;                 /* register file in use at the last SVC (differs from ctx inside fibers) */
    volatile uint32_t in_svc;    /* SVC number the thread is currently blocked in (0 = running guest code) */
} KThread;

typedef struct KEvent { HANDLE ev; char name[48]; } KEvent;
typedef struct Service Service;
typedef struct KSession {
    Service *obj;          /* object behind a non-domain session */
    int is_domain;
    Service *dom[512];     /* domain object table, index = object id */
} KSession;
typedef struct KShmem { uint64_t size; uint8_t *host; uint64_t mapped_at; char name[32]; } KShmem;
typedef struct KTransfer { uint64_t addr, size; } KTransfer;

typedef struct KObject {
    ObjType type;
    volatile LONG refs;
    union { KThread *thread; KEvent *event; KSession *session; KShmem *shmem; KTransfer *transfer; void *p; };
} KObject;

uint32_t   handle_new(ObjType t, void *p);
uint32_t   shmem_create(const char *name, uint64_t size);
KObject   *handle_get(uint32_t h);
uint32_t   handle_dup(uint32_t h);
void       handle_close(uint32_t h);
KThread   *cur_thread(void);

/* ---------------------------------------------------------------- memory map */
void mem_init(void);
void mem_map(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm, int commit);
void mem_unmap(uint64_t addr, uint64_t size);
int  mem_query(uint64_t addr, uint64_t *base, uint64_t *size, uint32_t *type, uint32_t *perm, uint32_t *attr);
uint64_t mem_alloc_alias(uint64_t size);   /* pick a free range in the alias region */

/* ---------------------------------------------------------------- threads / misc */
KThread *thread_create(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core);
void     thread_start(KThread *t);
uint64_t ticks_now(void);                  /* 19.2 MHz */
uint64_t tls_alloc(void);

/* ---------------------------------------------------------------- events helpers for services */
uint32_t event_create(const char *name, int signaled);  /* returns handle of a readable event */
void     event_signal(uint32_t h);

/* ---------------------------------------------------------------- IPC */
uint32_t ipc_connect_named(const char *name);
uint32_t ipc_request(Ctx *c, uint32_t session_handle);

/* ---------------------------------------------------------------- logging */
extern int g_log_svc, g_log_ipc;
void klog(const char *fmt, ...);
__declspec(noreturn) void kpanic(const char *fmt, ...);
