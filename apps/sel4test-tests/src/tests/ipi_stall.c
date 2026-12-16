/*
 * Copyright 2026, Borja Tarraso
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Regression tests for the cross-core TCB stall machinery and its
 * syscall-restart paths: invocations on a remotely running thread that
 * is busy in the kernel (syscall path) get the stall refused and the
 * invoking syscall restarted, covering
 *  - plain TCB invocations on a remotely running thread,
 *  - the final CNode_Delete of a TCB cap whose TCB runs remotely
 *    (finaliseCap stall, zombie-sentinel restart path),
 *  - reciprocal stalls between two cores (livelock probe; disabled until
 *    the kernel issues it exposed are fixed, see the note at the test
 *    definition),
 *  - on MCS, reply-object deletion on a cross-core donated
 *    scheduling-context chain.
 *
 * No timer service is used: delays are busy loops (the delay always runs
 * on a core different from the thread being waited for), and the
 * reciprocal test blocks on an endpoint while the two helpers hammer
 * each other.
 */

#include <autoconf.h>
#include <sel4test-driver/gen_config.h>

#include <stdio.h>
#include <sel4/sel4.h>
#include <vka/object.h>
#include <vka/capops.h>

#include "../helpers.h"

#define OP_ROUNDS 300
#define RECIP_OPS 2000

static volatile unsigned long stall_stop_flag;
static volatile unsigned long stall_spam_counter;
static volatile unsigned long stall_ops_a;
static volatile unsigned long stall_ops_b;

/* Helper: tight syscall loop so the remote core is frequently in kernel
 * mode via the syscall path (making stall IPIs get refused and restarted). */
static int stall_spam_fn(seL4_Word a0, seL4_Word a1, seL4_Word a2, seL4_Word a3)
{
    while (!stall_stop_flag) {
        seL4_Yield();
        stall_spam_counter++;
    }
    return 0;
}

/* Crude delay: only used while waiting for a thread on ANOTHER core. */
static void busy_delay(volatile unsigned long iters)
{
    for (volatile unsigned long i = 0; i < iters; i++) {
        /* nothing */
    }
}

/* One-directional hammer: control thread on its core does TCB operations
 * on a spammer pinned to another core. Every operation needs a remote
 * stall; when the spammer is in the kernel the stall is refused and the
 * syscall must be restarted transparently. */
int test_ipi_stall_hammer(env_t env)
{
    helper_thread_t t1;
    int error;
    seL4_Word prio = 97;

    ZF_LOGD("test_ipi_stall_hammer\n");

    create_helper_thread(env, &t1);
    set_helper_priority(env, &t1, prio);
    set_helper_affinity(env, &t1, 1);
    stall_stop_flag = 0;
    stall_spam_counter = 0;
    start_helper(env, &t1, (helper_fn_t) stall_spam_fn, 0, 0, 0, 0);

    /* let it start up on core 1 (it runs there, we only burn cycles here) */
    busy_delay(20000000);
    test_assert(stall_spam_counter > 0);

    seL4_CPtr tcb = get_helper_tcb(&t1);

    for (int i = 0; i < OP_ROUNDS; i++) {
        switch (i % 6) {
        case 0:
        case 1:
        case 2:
            /* SetPriority on a remotely running TCB */
            error = seL4_TCB_SetPriority(tcb, env->tcb, prio);
            test_error_eq(error, seL4_NoError);
            break;
        case 3:
#if defined(CONFIG_KERNEL_MCS) || CONFIG_MAX_NUM_NODES <= 1
            /* On MCS, affinity changes go through SetSchedParams, and
             * SetAffinity does not exist on uniprocessor builds; the
             * decode-level stall is already covered by SetPriority. */
            error = seL4_TCB_SetPriority(tcb, env->tcb, prio);
            test_error_eq(error, seL4_NoError);
#else
            /* SetAffinity to its own core: no-op move, still a full
             * invocation with decode-level stall */
            error = seL4_TCB_SetAffinity(tcb, 1);
            test_error_eq(error, seL4_NoError);
#endif
            break;
        case 4:
            error = seL4_TCB_Suspend(tcb);
            test_error_eq(error, seL4_NoError);
            /* while suspended it cannot be stalled: sanity that this works */
            error = seL4_TCB_SetPriority(tcb, env->tcb, prio);
            test_error_eq(error, seL4_NoError);
            error = seL4_TCB_Resume(tcb);
            test_error_eq(error, seL4_NoError);
            break;
        default:
            /* MCP update: ThreadControl with mcp only */
            error = seL4_TCB_SetMCPriority(tcb, env->tcb, 99);
            test_error_eq(error, seL4_NoError);
            break;
        }
    }

    /* the spammer must still be alive and running */
    test_assert(stall_spam_counter > 0);

    stall_stop_flag = 1;
    /* wake it if suspended */
    seL4_TCB_Resume(tcb);
    wait_for_helper(&t1);
    cleanup_helper(env, &t1);

    return sel4test_get_result();
}
DEFINE_TEST(IPSTALL0001, "Hammer TCB ops on a remote running thread (stall/restart)",
            test_ipi_stall_hammer, CONFIG_MAX_NUM_NODES > 1)

/* Helper A: hammers B (on the other core) with TCB operations, then
 * signals the control endpoint so the main thread can continue. */
static int stall_reciprocal_a(seL4_Word b_tcb, seL4_Word a_tcb, seL4_Word wake_ep, seL4_Word a3)
{
    for (int i = 0; i < RECIP_OPS; i++) {
        int error = seL4_TCB_SetPriority((seL4_CPtr) b_tcb, (seL4_CPtr) a_tcb, 97);
        if (error != seL4_NoError) {
            return error;
        }
        stall_ops_a++;
        seL4_Yield();
    }
    seL4_Send((seL4_CPtr) wake_ep, seL4_MessageInfo_new(0, 0, 0, 1));
    return 0;
}

/* Helper B: hammers A (on the other core) with TCB operations. */
static int stall_reciprocal_b(seL4_Word a_tcb, seL4_Word b_tcb, seL4_Word a2, seL4_Word a3)
{
    for (int i = 0; i < RECIP_OPS; i++) {
        int error = seL4_TCB_SetPriority((seL4_CPtr) a_tcb, (seL4_CPtr) b_tcb, 96);
        if (error != seL4_NoError) {
            return error;
        }
        stall_ops_b++;
        seL4_Yield();
    }
    return 0;
}

/* Reciprocal stall probe: A on core 0 and B on core 1 continuously do TCB
 * operations on each other, so both cores repeatedly try to stall each
 * other while being in the kernel. The CLH lock should still make
 * progress. A livelock shows up as this test never finishing. The main
 * thread blocks on an endpoint while they work so that core 0 is free
 * for helper A. */
int test_ipi_stall_reciprocal(env_t env)
{
    helper_thread_t ha, hb;
    int error;
    seL4_Word badge;

    ZF_LOGD("test_ipi_stall_reciprocal\n");

    create_helper_thread(env, &ha);
    set_helper_priority(env, &ha, 97);
    set_helper_mcp(env, &ha, 99);
    set_helper_affinity(env, &ha, 0);

    create_helper_thread(env, &hb);
    set_helper_priority(env, &hb, 97);
    set_helper_mcp(env, &hb, 99);
    set_helper_affinity(env, &hb, 1);

    vka_object_t wake_ep = {0};
    error = vka_alloc_endpoint(&env->vka, &wake_ep);
    test_error_eq(error, 0);

    seL4_CPtr a_tcb = get_helper_tcb(&ha);
    seL4_CPtr b_tcb = get_helper_tcb(&hb);

    stall_ops_a = 0;
    stall_ops_b = 0;

    /* the authority arg for SetPriority is the acting thread's own TCB */
    start_helper(env, &ha, (helper_fn_t) stall_reciprocal_a, b_tcb, a_tcb, wake_ep.cptr, 0);
    start_helper(env, &hb, (helper_fn_t) stall_reciprocal_b, a_tcb, b_tcb, 0, 0);

    /* Block until A has finished its rounds. If the two cores livelock
     * each other this never returns. */
    seL4_CPtr reply = vka_alloc_reply_leaky(&env->vka);
    api_recv(wake_ep.cptr, &badge, reply);

    /* both must have made progress */
    test_assert(stall_ops_a == RECIP_OPS);
    test_assert(stall_ops_b > 100);

    error = wait_for_helper(&ha);
    test_error_eq(error, seL4_NoError);
    /* B may have finished its rounds already or be close behind */
    error = wait_for_helper(&hb);
    test_error_eq(error, seL4_NoError);

    cleanup_helper(env, &ha);
    cleanup_helper(env, &hb);
    vka_free_object(&env->vka, &wake_ep);

    return sel4test_get_result();
}
/* The reciprocal livelock probe is disabled until the kernel issues it
 * exposed are fixed (tracked in seL4/seL4#1888):
 *
 *  - on MCS, the mutual-restart livelock that the SMP lock redesign
 *    (kernel commit 828de76) describes as theoretical is reachable: two
 *    cores continuously invoking TCB operations on each other starve the
 *    CLH lock waiter for minutes, because a stall IPI can only be
 *    serviced while the target core is itself waiting for the big kernel
 *    lock;
 *  - on non-MCS, the same workload intermittently makes the kernel
 *    reject a restarted TCB invocation with "Truncated message"
 *    (observed on IMX93 debug SMP hardware), i.e. the restart is not
 *    always transparent.
 *
 * Re-enable once the kernel is fixed. */
#define IPSTALL_LIVELOCK_PROBE 0
DEFINE_TEST(IPSTALL0002, "Reciprocal cross-core stalls (livelock probe)",
            test_ipi_stall_reciprocal, CONFIG_MAX_NUM_NODES > 1 && IPSTALL_LIVELOCK_PROBE)

/* Final CNode_Delete of a TCB cap whose TCB is running on another core:
 * finaliseCap(TCB, final) stalls the remote core; when refused this
 * returns the Zombie sentinel and the delete syscall is restarted. */
int test_ipi_stall_final_delete(env_t env)
{
    helper_thread_t t1;
    int error;
    seL4_CPtr copy;

    ZF_LOGD("test_ipi_stall_final_delete\n");

    create_helper_thread(env, &t1);
    set_helper_priority(env, &t1, 97);
    set_helper_affinity(env, &t1, 1);
    stall_stop_flag = 0;
    start_helper(env, &t1, (helper_fn_t) stall_spam_fn, 0, 0, 0, 0);

    busy_delay(20000000);

    seL4_CPtr tcb = get_helper_tcb(&t1);

    /* make a non-final copy first so we can exercise the final delete */
    copy = get_free_slot(env);
    error = cnode_copy(env, tcb, copy, seL4_AllRights);
    test_error_eq(error, seL4_NoError);

    /* delete the copy: not final, no stall needed */
    error = cnode_delete(env, copy);
    test_error_eq(error, seL4_NoError);

    /* delete the final cap: remotely running thread, stall required.
     * This is the finaliseSlot Zombie-sentinel path; the syscall restarts
     * internally until the remote core can be stalled. */
    error = cnode_delete(env, tcb);
    test_error_eq(error, seL4_NoError);

    /* the TCB object must be gone now: operations on the old cap fail */
    error = seL4_TCB_Suspend(tcb);
    test_assert(error != seL4_NoError);

    /* resources of t1 are freed by the delete; do not cleanup_helper */

    return sel4test_get_result();
}
DEFINE_TEST(IPSTALL0003, "Final delete of remote running TCB cap (zombie restart path)",
            test_ipi_stall_final_delete, CONFIG_MAX_NUM_NODES > 1)

#ifdef CONFIG_KERNEL_MCS

/* MCS cross-core reply-chain corner: client (core 1) calls proxy which
 * calls server; the client's scheduling context is donated down the
 * chain and the server runs on core 1 (spamming syscalls). The control
 * thread on core 0 deletes the server's reply object: the kernel must
 * stall the server on core 1 (reply_can_remove_smp -> remoteTCBStall),
 * possibly refused and restarted while the server is in the kernel, then
 * return the scheduling context along the chain. */

static volatile unsigned long stall_chain_state;

static void stall_chain_server_fn(seL4_CPtr ep, volatile unsigned long *state, seL4_CPtr reply)
{
    /* take the call (SC donation lands here), then spam syscalls while
     * holding the donated SC on the client's core */
    api_nbsend_recv(ep, seL4_MessageInfo_new(0, 0, 0, 0), ep, NULL, reply);
    while (1) {
        seL4_Yield();
        (*state)++;
    }
}

static void stall_chain_proxy_fn(seL4_CPtr in, seL4_CPtr out, seL4_CPtr reply)
{
    /* signal init + wait for the client's call */
    api_nbsend_recv(in, seL4_MessageInfo_new(0, 0, 0, 0), in, NULL, reply);
    /* forward: call the server, donating the SC further */
    seL4_Call(out, seL4_MessageInfo_new(0, 0, 0, 0));
    /* not reached in this test */
    while (1) {
        seL4_Yield();
    }
}

static void stall_chain_client_fn(seL4_CPtr ep, volatile unsigned long *state)
{
    seL4_Call(ep, seL4_MessageInfo_new(0, 0, 0, 0));
    if (state != NULL) {
        (*state)++;
    }
}

int test_ipi_stall_reply_chain(env_t env)
{
    helper_thread_t client, proxy, server;
    int error;

    ZF_LOGD("test_ipi_stall_reply_chain\n");

    seL4_CPtr ep = vka_alloc_endpoint_leaky(&env->vka);
    seL4_CPtr ep2 = vka_alloc_endpoint_leaky(&env->vka);
    seL4_CPtr proxy_reply = vka_alloc_reply_leaky(&env->vka);
    seL4_CPtr server_reply = vka_alloc_reply_leaky(&env->vka);

    stall_chain_state = 0;

    create_passive_thread(env, &server, (helper_fn_t) stall_chain_server_fn, ep2,
                          (seL4_Word) &stall_chain_state, server_reply, 0);

    create_passive_thread(env, &proxy, (helper_fn_t) stall_chain_proxy_fn, ep, ep2, proxy_reply, 0);

    create_helper_thread(env, &client);
    /* the client's SC lives on core 1, so the whole donated chain
     * (proxy, server) migrates to and runs on core 1 */
    set_helper_affinity(env, &client, 1);
    start_helper(env, &client, (helper_fn_t) stall_chain_client_fn, ep, 0, 0, 0);

    /* let client -> proxy -> server form (chain runs on core 1) */
    busy_delay(50000000);
    test_gt(stall_chain_state, 0);

    /* delete the server's reply object from core 0 while the server is
     * running (and syscall spamming) on core 1: requires a remote stall,
     * refused and restarted while the server is in the kernel. */
    ZF_LOGD("deleting server reply cap\n");
    error = cnode_delete(env, server_reply);
    test_eq(error, seL4_NoError);

    /* the server must have lost the donated SC: it cannot run again */
    unsigned long prev_state = stall_chain_state;
    busy_delay(50000000);
    test_eq(stall_chain_state, prev_state);

    /* kill the proxy's reply cap too so the client is no longer blocked
     * on the reply chain (as in SCHED_CONTEXT_0011) */
    error = cnode_delete(env, proxy_reply);
    test_eq(error, seL4_NoError);

    /* client's call never completed: skip it and let the client finish */
    restart_after_syscall(env, &client);
    wait_for_helper(&client);
    ZF_LOGD("client finished\n");

    /* proxy and server are passive/inactive and leaked like in
     * SCHED_CONTEXT_0011 */

    return sel4test_get_result();
}
DEFINE_TEST(IPSTALL0004, "Reply-cap delete on cross-core donated SC chain (reply stall/restart)",
            test_ipi_stall_reply_chain, config_set(CONFIG_KERNEL_MCS) &&CONFIG_MAX_NUM_NODES > 1)

#endif /* CONFIG_KERNEL_MCS */
