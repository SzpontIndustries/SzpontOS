#ifndef _SCHED_H
#define _SCHED_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>
#include <stdint.h>

#define CSIGNAL 0x000000ff
#define CLONE_VM 0x00000100
#define CLONE_FS 0x00000200
#define CLONE_FILES 0x00000400
#define CLONE_SIGHAND 0x00000800
#define CLONE_VFORK 0x00002000
#define CLONE_THREAD 0x00010000
#define CLONE_SYSVSEM 0x00040000
#define CLONE_SETTLS 0x00080000
#define CLONE_PARENT_SETTID 0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID 0x01000000

#define CPU_SETSIZE 1024
#define __NCPUBITS (8 * sizeof(uint64_t))

typedef struct {
    uint64_t __bits[CPU_SETSIZE / __NCPUBITS];
} cpu_set_t;

#define CPU_ZERO(set) \
    do { \
        cpu_set_t *__s = (set); \
        for (size_t __i = 0; __i < sizeof(__s->__bits) / sizeof(__s->__bits[0]); __i++) \
            __s->__bits[__i] = 0; \
    } while (0)

#define CPU_SET(cpu, set) \
    do { \
        size_t __c = (size_t)(cpu); \
        if (__c < CPU_SETSIZE) \
            (set)->__bits[__c / __NCPUBITS] |= (1ULL << (__c % __NCPUBITS)); \
    } while (0)

#define CPU_CLR(cpu, set) \
    do { \
        size_t __c = (size_t)(cpu); \
        if (__c < CPU_SETSIZE) \
            (set)->__bits[__c / __NCPUBITS] &= ~(1ULL << (__c % __NCPUBITS)); \
    } while (0)

#define CPU_ISSET(cpu, set) \
    (((size_t)(cpu) < CPU_SETSIZE) ? (((set)->__bits[(size_t)(cpu) / __NCPUBITS] & (1ULL << ((size_t)(cpu) % __NCPUBITS))) != 0) : 0)

#define CPU_COUNT(set) \
    ({ \
        const cpu_set_t *__s = (set); \
        int __cnt = 0; \
        for (size_t __i = 0; __i < sizeof(__s->__bits) / sizeof(__s->__bits[0]); __i++) \
            __cnt += __builtin_popcountll(__s->__bits[__i]); \
        __cnt; \
    })

struct sched_param {
    int sched_priority;
};

int clone(int (*fn)(void *), void *child_stack, int flags, void *arg, ...);
int sched_yield(void);
int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask);
int sched_get_priority_max(int policy);
int sched_get_priority_min(int policy);

static inline int sched_getcpu(void) {
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _SCHED_H */
