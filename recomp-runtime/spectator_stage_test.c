/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "spectator_stage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
enum {
    LOW = 0x0087a000u,
    HIGH = 0x0087c000u,
    STACK = 0x0087bf00u,
    MOTION_EVENT = 0x0087ae95u,
    SIDE_STRIDE = 0x94u,
};
static uint8_t memory[HIGH - LOW];
uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address < LOW || address + width > HIGH) {
        fprintf(stderr, "unexpected access %08x\n", address);
        abort();
    }
    return memory + (address - LOW);
}
uint32_t *recomp_memory_u32_checked(uint32_t address) { return (uint32_t *)(void *)recomp_memory(address, 4u); }

static unsigned get8(uint32_t at) { return *recomp_memory(at, 1u); }
static void put8(uint32_t at, unsigned v) { *recomp_memory(at, 1u) = (uint8_t)v; }

/* The game's side of it. */
static uint32_t session_active, local_slot, stream_active, stream_frame;
static void ret(uint32_t eax)
{
    recomp_runtime.registers.esp += 4u;
    recomp_runtime.registers.eax = eax;
    recomp_runtime.registers.ecx = 0xdeadbeefu; /* caller-saved scratch */
    recomp_runtime.arithmetic_flags = 0x55u;
}
void sub_0029F790(void) { ret(session_active); }
void sub_00298F70(void) { ret(local_slot); }
void sub_000FF930(void) { ret(stream_active); }
void sub_000FF990(void) { ret(stream_frame); }

/* battle_side_reset: zeroes 0x87ae60..0x87ae94 of the side and leaves 0x87ae95. */
void sub_000C3C60(void)
{
    const uint32_t side = *recomp_memory(recomp_runtime.registers.esp + 4u, 1u);
    memset(recomp_memory(0x0087ae60u + side * SIDE_STRIDE, 0x35u), 0, 0x35u);
    recomp_runtime.registers.esp += 4u;
    recomp_runtime.registers.eax = 0x0087ae30u + side * SIDE_STRIDE;
    recomp_runtime.registers.ecx = 0x11u;
    recomp_runtime.arithmetic_flags = 0x3u;
}

static void set_triggers(unsigned motion0, unsigned kind0, unsigned motion1, unsigned kind1)
{
    put8(0x0087ae95u, motion0);
    put8(0x0087ae74u, kind0);
    put8(0x0087af29u, motion1);
    put8(0x0087af08u, kind1);
}

/* 0x1d28a0 on a stream frame: the stream's triggers (all clear) in place of the local. */
static unsigned exchanges;
void sub_001D28A0(void)
{
    ++exchanges;
    if (stream_active && stream_frame) set_triggers(0u, 0u, 0u, 0u);
    recomp_runtime.registers.esp += 4u;
    recomp_runtime.registers.eax = 0x1234u;
    recomp_runtime.registers.ecx = 0x22u;
    recomp_runtime.arithmetic_flags = 0x1u;
}

static void call(uint32_t address, const uint32_t *args, unsigned count)
{
    recomp_runtime.registers.esp = STACK;
    for (unsigned i = count; i > 0u; --i) {
        recomp_runtime.registers.esp -= 4u;
        memcpy(recomp_memory(recomp_runtime.registers.esp, 4u), &args[i - 1u], 4u);
    }
    recomp_runtime.registers.esp -= 4u;
    memset(recomp_memory(recomp_runtime.registers.esp, 4u), 0xcc, 4u);
    recomp_runtime.registers.edi = 0x00abcdefu;
    recomp_spectator_stage_lookup_manual(address)();
}

static int triggers_are(unsigned motion0, unsigned kind0, unsigned motion1, unsigned kind1)
{
    return get8(0x0087ae95u) == motion0 && get8(0x0087ae74u) == kind0 && get8(0x0087af29u) == motion1 &&
        get8(0x0087af08u) == kind1;
}

/* The caller sees the game body's registers and flags, ESP past the ret. */
static int as_returned(uint32_t args, uint32_t eax, uint32_t ecx, uint32_t flags)
{
    return recomp_runtime.registers.esp == STACK - 4u * args && recomp_runtime.registers.eax == eax &&
        recomp_runtime.registers.ecx == ecx && recomp_runtime.registers.edi == 0x00abcdefu &&
        recomp_runtime.arithmetic_flags == flags;
}

static void test_side_reset(void)
{
    for (uint32_t side = 0u; side < 2u; ++side) {
        /* An online spectator: the stale pulse goes with the rest of the side. */
        session_active = 1u, local_slot = UINT32_MAX;
        put8(MOTION_EVENT + side * SIDE_STRIDE, 2u);
        put8(MOTION_EVENT + (side ^ 1u) * SIDE_STRIDE, 2u);
        call(0x000c3c60u, &side, 1u);
        expect("spectator side cleared", get8(MOTION_EVENT + side * SIDE_STRIDE) == 0u);
        expect("spectator other side kept", get8(MOTION_EVENT + (side ^ 1u) * SIDE_STRIDE) == 2u);
        expect("spectator reset returns", as_returned(1u, 0x0087ae30u + side * SIDE_STRIDE, 0x11u, 0x3u));

        /* An online fighter and offline play keep the game's body. */
        local_slot = side;
        put8(MOTION_EVENT + side * SIDE_STRIDE, 2u);
        call(0x000c3c60u, &side, 1u);
        expect("fighter side kept", get8(MOTION_EVENT + side * SIDE_STRIDE) == 2u);
        expect("fighter reset returns", as_returned(1u, 0x0087ae30u + side * SIDE_STRIDE, 0x11u, 0x3u));
        session_active = 0u, local_slot = UINT32_MAX;
        call(0x000c3c60u, &side, 1u);
        expect("offline side kept", get8(MOTION_EVENT + side * SIDE_STRIDE) == 2u);
    }
}

static void test_stage51(void)
{
    /* A fighter (or offline): the stage sees the local triggers. */
    stream_active = 0u, stream_frame = 0u;
    set_triggers(2u, 4u, 2u, 4u);
    call(0x001d28a0u, NULL, 0u);
    expect("fighter triggers kept", triggers_are(2u, 4u, 2u, 4u));
    expect("fighter exchange returns", as_returned(0u, 0x1234u, 0x22u, 0x1u));

    /* A spectator's stream frame: the game's own overwrite. */
    stream_active = 1u, stream_frame = 0x00df37d4u;
    set_triggers(2u, 4u, 2u, 4u);
    call(0x001d28a0u, NULL, 0u);
    expect("stream frame triggers", triggers_are(0u, 0u, 0u, 0u));

    /* The gap between batches: no stale trigger reaches the wall. */
    stream_frame = 0u;
    set_triggers(2u, 4u, 2u, 4u);
    call(0x001d28a0u, NULL, 0u);
    expect("gap frame triggers cleared", triggers_are(0u, 0u, 0u, 0u));
    expect("gap frame exchange returns", as_returned(0u, 0x1234u, 0x22u, 0x1u));
    expect("every exchange ran the game's body", exchanges == 3u);
}

int main(void)
{
    test_side_reset();
    test_stage51();
    expect("unhooked address", recomp_spectator_stage_lookup_manual(0x001d2b60u) == NULL);
    if (failures == 0) puts("spectator stage tests passed");
    return failures == 0 ? 0 : 1;
}
