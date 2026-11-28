/* SPDX-License-Identifier: MIT */
#include "../core/gm20b_mmu.h"
#include "../core/report.h"
#include "../core/identity.h"
#include "../core/gpfifo.h"
#include "../core/execute.h"
#include "../core/submission.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
void test_execute_init(void);
void test_boot_bar1(void);

static void test_mmu(void)
{
    struct tg_gpu_va_indices indices;
    uint64_t entry;

    assert(tg_gpu_va_indices(0, &indices));
    assert(indices.directory == 0 && indices.small_page == 0);
    assert(tg_gpu_va_indices(0x03fff000, &indices));
    assert(indices.directory == 0 && indices.small_page == 16383);
    assert(tg_gpu_va_indices(0x04000000, &indices));
    assert(indices.directory == 1 && indices.small_page == 0);
    assert(tg_gpu_va_indices(UINT64_C(0xfffffff000), &indices));
    assert(indices.directory == 16383 && indices.small_page == 16383);
    assert(!tg_gpu_va_indices(TG_GPU_VA_LIMIT, &indices));
    assert(!tg_gpu_va_indices(1, &indices));

    /* Physical addresses above 4 GiB must survive encoding. GM20B SoC DRAM uses
     * VIDMEM: PTE target 0, small PDE target 1 plus VOL, and PDB target 0.
     */
    assert(tg_gpu_pte_4k(UINT64_C(0x170001000), false, false, &entry));
    assert(entry == UINT64_C(0x0000000001700011));
    assert(tg_gpu_pte_4k(UINT64_C(0x170001000), true, true, &entry));
    assert(entry == UINT64_C(0x0000000101700015));
    assert(tg_gpu_pde_small(UINT64_C(0x170020000), &entry));
    assert(entry == UINT64_C(0x0170020500000000));
    assert(tg_gpu_instance_pdb(UINT64_C(0x170040000), &entry));
    assert(entry == UINT64_C(0x170040804));

    entry = UINT64_C(0xdeadbeef);
    assert(!tg_gpu_pte_4k(TG_GPU_VA_LIMIT, false, false, &entry));
    assert(!tg_gpu_pte_4k(0x1234, false, false, &entry));
    assert(!tg_gpu_pde_small(0x1234, &entry));
    assert(!tg_gpu_instance_pdb(TG_GPU_VA_LIMIT, &entry));
    assert(entry == UINT64_C(0xdeadbeef));
    assert(!tg_gpu_pte_4k(0x1000, false, false, NULL));
}

static void test_report(void)
{
    uint32_t words[TG_GPU_REPORT_WORDS + 1];
    uint32_t unchanged[TG_GPU_REPORT_WORDS + 1];
    memset(words, 0xa5, sizeof(words));
    memcpy(unchanged, words, sizeof(words));
    assert(!tg_gpu_build_report(words, TG_GPU_REPORT_WORDS - 1,
                               0x10000, 0x13579bdf));
    assert(!tg_gpu_build_report(words, TG_GPU_REPORT_WORDS,
                               0x10001, 0x13579bdf));
    assert(!tg_gpu_build_report(words, TG_GPU_REPORT_WORDS,
                               TG_GPU_VA_LIMIT, 0x13579bdf));
    assert(memcmp(words, unchanged, sizeof(words)) == 0);
    assert(tg_gpu_build_report(words, TG_GPU_REPORT_WORDS,
                              UINT64_C(0x1234567000), 0x13579bdf));
    /* SET_REPORT_SEMAPHORE_A/B/C: high address, low address, payload. */
    assert(words[2] == 0x12);
    assert(words[3] == 0x34567000);
    assert(words[4] == 0x13579bdf);
    assert(words[TG_GPU_REPORT_WORDS] == 0xa5a5a5a5);
    assert(tg_gpu_build_report(words, TG_GPU_REPORT_WORDS,
                              UINT64_C(0xfffffffffc), 0x2468ace0));
    assert(words[2] == 0xff && words[3] == 0xfffffffc);
    assert(words[4] == 0x2468ace0);
}

static void test_private_channel(void)
{
    static _Alignas(4096) uint8_t arena[TG_GPU_ARENA_BYTES];
    const uint32_t values[2] = {0x13579bdf, 0x2468ace0};
    uint64_t *pde = (uint64_t *)arena;
    uint64_t *pte = (uint64_t *)(arena + 0x20000);
    uint32_t *ramfc = (uint32_t *)(arena + 0x40000);
    uint32_t *commands = (uint32_t *)(arena + 0x43000);
    uint32_t *fence = (uint32_t *)(arena + 0x44000);
    uint32_t *runlist = (uint32_t *)(arena + 0x45000);
    uint32_t *userd = (uint32_t *)(arena + 0x41000);
    assert(tg_gpu_prepare_arena(arena, 0xc0000000, sizeof(arena), values));
    assert(pde[0] == UINT64_C(0x00c0020500000000));
    assert(pde[1] == 0 && pte[0] == 0 && pte[20] == 0);
    assert((pte[16] & 5) == 5 && (pte[17] & 5) == 5); /* read-only commands */
    assert((pte[18] & 5) == 1 && (pte[19] & 5) == 1); /* writable fence/userd */
    assert(ramfc[128] == 0xc0000804 && ramfc[130] == 0x00fff000);
    assert(ramfc[2] == 0xc0041000 && ramfc[18] == 0x10000);
    assert(ramfc[0] == 0 && ramfc[5] == 0 && userd[35] == 0 && userd[34] == 0);
    assert(commands[0] == 0x20040004 && commands[4] == 0x01100002);
    assert(commands[2] == 0x12000 && commands[3] == values[0]);
    assert(commands[7] == 0x12004 && commands[8] == values[1]);
    assert(fence[0] == 0xdeadbeef && fence[1] == 0xdeadbeef);
    /* Vendor runlist: one-channel TSG, default timeslice, then CHID zero. */
    assert(runlist[0] == 0x0600e000 && runlist[1] == 0);
    assert(runlist[2] == 0 && runlist[3] == 0);
    assert(tg_gpu_prepare_arena(arena, 0xfff80000, sizeof(arena), values));
    assert(runlist[0] == 0x0600e000 && runlist[1] == 0);
    assert(!tg_gpu_prepare_arena(arena, 0xc0000001, sizeof(arena), values));
    assert(!tg_gpu_prepare_arena(arena, 0xffff0000, sizeof(arena), values));
    assert(!tg_gpu_prepare_arena(arena, 0xc0000000, 4096, values));
    {
        uint8_t surface[0x1600];
        struct tg_gpu_gr_payload fw = {0};
        uint32_t *gr_inst=(uint32_t *)(arena+TG_GPU_GR_INSTANCE_OFFSET);
        assert(tg_gpu_prepare_arena(arena,0xc0000000,sizeof(arena),values));
        memset(surface,0x4b,sizeof(surface)); fw.surface=surface; fw.image.size=sizeof(surface);
        for (unsigned i=0;i<2;++i) {
            struct tg_gpu_gr_falcon_image *f=&fw.image.falcon[i];
            f->boot=(struct tg_gpu_gr_segment){i*0x1000,4};
            f->code=(struct tg_gpu_gr_segment){i*0x1000+0x100,4};
            f->data=(struct tg_gpu_gr_segment){i*0x1000+0x200,4};
            f->boot_signature=i ? 0x3d3d65e2 : 0x9121ab5c;
        }
        assert(tg_gpu_prepare_gr_arena(arena,0xc0000000,sizeof(arena),&fw));
        assert(gr_inst[128]==0xc0000804 && gr_inst[129]==0 && gr_inst[130]==0xfff000);
        assert(gr_inst[0]==0 && gr_inst[18]==0); /* no firmware GPFIFO/channel */
        assert((pte[32]&5)==5 && (pte[33]&5)==5 && pte[34]==0);
        assert(((pte[32]>>4)&0xffffff)==0xc0050);
        assert(!memcmp(arena+TG_GPU_GR_SURFACE_OFFSET,surface,sizeof(surface)));
        assert(arena[TG_GPU_GR_SURFACE_OFFSET+sizeof(surface)]==0);
        assert(fence[0]==0xdeadbeef && fence[1]==0xdeadbeef);
        assert(tg_gpu_prepare_acr_arena(arena,0xc0000000,sizeof(arena)));
        uint32_t *pmu_inst=(uint32_t *)(arena+TG_GPU_ACR_INSTANCE_OFFSET);
        assert(pmu_inst[128]==0xc0000804 && pmu_inst[129]==0 && pmu_inst[130]==0xfff000);
        assert(pmu_inst[0]==0 && pmu_inst[18]==0);
        assert(pte[63]==0 && pte[96]==0); /* Only the reserved 128 KiB surface. */
        for (unsigned i=0;i<32;++i) {
            assert((pte[64+i]&5)==5); /* Read-only; staging is CPU-owned. */
            assert(((pte[64+i]>>4)&0xffffff)==0xc0060+i);
        }
        assert(gr_inst[128]==0xc0000804 && !memcmp(arena+TG_GPU_GR_SURFACE_OFFSET,surface,sizeof(surface)));
        assert(fence[0]==0xdeadbeef && fence[1]==0xdeadbeef && !userd[35]);
        assert(!tg_gpu_prepare_acr_arena(arena,0xc0000001,sizeof(arena)));
        assert(!tg_gpu_prepare_acr_arena(arena,0xffff0000,sizeof(arena)));
        assert(!tg_gpu_prepare_acr_arena(arena,0xc0000000,sizeof(arena)-1));
        fw.image.size=TG_GPU_GR_SURFACE_BYTES+1;
        assert(!tg_gpu_prepare_gr_arena(arena,0xc0000000,sizeof(arena),&fw));
    }
}

static void test_submission(void)
{
    static _Alignas(4096) uint32_t command[TG_GPU_COMMAND_BYTES/4], instance[4096/4];
    uint32_t *push=command+TG_GPU_COMMAND_PUSH/4, *userd=command+TG_GPU_COMMAND_USERD/4;
    uint32_t *runlist=command+TG_GPU_COMMAND_RUNLIST/4;
    memset(instance,0xa5,sizeof(instance));
    assert(tg_gpu_prepare_submission(command,sizeof(command),0xc0000000,0x4000000,
        instance,sizeof(instance),0xc0040000,0x20000000,40,0x13579bdf));
    assert(command[0]==0x20000000 && command[1]==0x2800); /* USER application */
    assert(command[2]==0x4001000 && command[3]==0x80001100); /* KERNEL completion, wait */
    assert(push[0]==0x2001001e && push[1]==1); /* WFI, scope ALL */
    assert(push[2]==0x20010014 && push[3]==0x13579bdf); /* SET_REFERENCE */
    assert(command[TG_GPU_COMMAND_FENCE/4]==0xeca86420 && userd[35]==0);
    assert(instance[0]==0 && instance[2]==0xc0002000 && instance[18]==0x4000000 && instance[57]==0);
    assert(instance[128]==0xa5a5a5a5 && instance[131]==0xa5a5a5a5);
    assert(runlist[0]==0x0600e000 && runlist[1]==0);
    assert(runlist[2]==0 && runlist[3]==0);
    assert(!tg_gpu_prepare_submission(command,sizeof(command),UINT64_C(1)<<34,0x4000000,
        instance,sizeof(instance),0xc0040000,0x20000000,40,0x2468ace0));
    assert(!tg_gpu_prepare_submission(command,sizeof(command),0xc0000000,0x4000000,
        instance,sizeof(instance),0xc0040000,0x20000000,0x800000,0x2468ace0));
    assert(command[TG_GPU_COMMAND_FENCE/4]==0xeca86420 && push[3]==0x13579bdf);
    {
        uint32_t gp_put = 0;
        assert(tg_gpu_prepare_indirect_submission(command, sizeof(command), 0xc0000000, 0x4000000,
            instance, sizeof(instance), 0xc0040000, 0x20000000, 24,
            0x30000000, 40, 0, 0x55aa1234, &gp_put));
        assert(gp_put == 3);
        assert(command[0] == 0x20000000 && command[1] == 0x1800);
        assert(command[2] == 0x30000000 && command[3] == 0x80002800);
        assert(command[4] == 0x04001000 && command[5] == 0x80001100);
        assert(command[6] == 0 && command[7] == 0);

        assert(tg_gpu_prepare_indirect_submission(command, sizeof(command), 0xc0000000, 0x4000000,
            instance, sizeof(instance), 0xc0040000, 0x20000000, 48,
            0x31000000, 12, 16, 0x66bb5678, &gp_put));
        assert(gp_put == 4);
        assert(command[0] == 0x20000000 && command[1] == 0x1000);
        assert(command[2] == 0x31000000 && command[3] == 0x80000c00);
        assert(command[4] == 0x20000010 && command[5] == 0x2000);
        assert(command[6] == 0x04001000 && command[7] == 0x80001100);

        assert(!tg_gpu_prepare_indirect_submission(command, sizeof(command), 0xc0000000, 0x4000000,
            instance, sizeof(instance), 0xc0040000, 0x20000000, 48,
            0x31000000, 12, 48, 0x1, &gp_put));
        assert(!tg_gpu_prepare_indirect_submission(command, sizeof(command), 0xc0000000, 0x4000000,
            instance, sizeof(instance), 0xc0040000, 0x20000000, 24,
            0x30000002, 40, 0, 0x1, &gp_put));
    }
}

/* Oracle for the original worker: clear both complete data regions before
 * copying the immutable prefix. The production helper must produce exactly
 * these bytes, not just equivalent command words. */
static void stage_payload_full_clear(void *commands, const void *payload,
                                     size_t bytes, bool has_qmd)
{
    uint8_t *dst = commands;
    memset(dst + TG_GPU_COMMAND_CAPTURE, 0, TG_GPU_COMMAND_CAPTURE_BYTES);
    memcpy(dst + TG_GPU_COMMAND_CAPTURE, payload, bytes);
    memset(dst + TG_GPU_COMMAND_QMD, 0, TG_GPU_COMMAND_QMD_BYTES);
    if (has_qmd)
        memcpy(dst + TG_GPU_COMMAND_QMD, payload, bytes);
}

static void test_submission_staging(void)
{
    enum { GUARD_PREFIX = 4096, GUARD_SUFFIX = 64 };
    static _Alignas(4096) uint32_t actual[(GUARD_PREFIX + TG_GPU_COMMAND_BYTES + GUARD_SUFFIX) / 4];
    static uint32_t expected[sizeof(actual) / sizeof(actual[0])];
    static _Alignas(4096) uint32_t instance[4096 / 4];
    static uint32_t saved_instance[sizeof(instance) / sizeof(instance[0])];
    static uint32_t snapshot[TG_GPU_COMMAND_CAPTURE_BYTES / 4 + 2];
    static uint32_t saved_snapshot[sizeof(snapshot) / sizeof(snapshot[0])];
    uint8_t *commands = (uint8_t *)actual + GUARD_PREFIX;
    uint8_t *reference = (uint8_t *)expected + GUARD_PREFIX;
    const uint32_t *payload = snapshot + 1;
    size_t valid_cases = 0, rejected_cases = 0;
    uint32_t sequence = 1;

    memset(actual, 0xa5, sizeof(actual));
    memset(instance, 0xc3, sizeof(instance));
    for (size_t i = 0; i < sizeof(snapshot) / sizeof(snapshot[0]); ++i)
        snapshot[i] = 0x9e3779b9u * (uint32_t)i ^ 0x5c3a976du;
    memcpy(saved_snapshot, snapshot, sizeof(snapshot));

    /* Every legal DWORD size in both modes, including page/cacheline edges
     * and a zero-length tail. Alternate context-tagged control/PDB bytes and
     * poison old capture/QMD data, as after another packet or QMD writeback. */
    for (size_t bytes = 4; bytes <= TG_GPU_COMMAND_CAPTURE_BYTES; bytes += 4) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            const bool has_qmd = mode != 0;
            const uint64_t va = mode ? 0x8000000 : 0x4000000;
            memset(commands + TG_GPU_COMMAND_CAPTURE, 0x5a, TG_GPU_COMMAND_CAPTURE_BYTES);
            memset(commands + TG_GPU_COMMAND_QMD, 0x3c, TG_GPU_COMMAND_QMD_BYTES);
            instance[128] = 0x80000000u | sequence;
            instance[129] = mode;
            assert(tg_gpu_prepare_submission(commands, TG_GPU_COMMAND_BYTES, 0xc0000000, va,
                instance, sizeof(instance), 0xc0040000, va + TG_GPU_COMMAND_CAPTURE,
                (uint32_t)bytes, sequence++));
            memcpy(saved_instance, instance, sizeof(instance));
            memcpy(expected, actual, sizeof(actual));
            stage_payload_full_clear(reference, payload, bytes, has_qmd);
            assert(tg_gpu_stage_submission_payload(commands, TG_GPU_COMMAND_BYTES,
                                                   payload, bytes, has_qmd));
            assert(memcmp(actual, expected, sizeof(actual)) == 0);
            assert(memcmp(instance, saved_instance, sizeof(instance)) == 0);
            assert(memcmp(snapshot, saved_snapshot, sizeof(snapshot)) == 0);
            ++valid_cases;
        }
    }
    assert(valid_cases == 2 * (TG_GPU_COMMAND_CAPTURE_BYTES / 4));

    /* Adjacent but non-overlapping sources remain legal. Guards are compared
     * along with all 144 KiB, including ring/USERD/completion/runlist bytes. */
    const void *adjacent[] = {commands - 4, commands + TG_GPU_COMMAND_BYTES};
    for (size_t i = 0; i < sizeof(adjacent) / sizeof(adjacent[0]); ++i) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            memcpy(expected, actual, sizeof(actual));
            stage_payload_full_clear(reference, adjacent[i], 4, mode != 0);
            assert(tg_gpu_stage_submission_payload(commands, TG_GPU_COMMAND_BYTES + GUARD_SUFFIX,
                                                   adjacent[i], 4, mode != 0));
            assert(memcmp(actual, expected, sizeof(actual)) == 0);
            ++valid_cases;
        }
    }

    /* Invalid metadata must fail before touching either data or publication
     * control bytes. In particular reject overlap before any tail memset can
     * destroy the alleged immutable source. No fabricated pointer is read. */
    const struct {
        void *commands;
        size_t command_bytes;
        const void *payload;
        size_t payload_bytes;
    } bad[] = {
        {NULL, TG_GPU_COMMAND_BYTES, payload, 4},
        {commands, TG_GPU_COMMAND_BYTES, NULL, 4},
        {commands, 0, payload, 4},
        {commands, TG_GPU_COMMAND_BYTES - 1, payload, 4},
        {commands, TG_GPU_COMMAND_BYTES, payload, 0},
        {commands, TG_GPU_COMMAND_BYTES, payload, 1},
        {commands, TG_GPU_COMMAND_BYTES, payload, 2},
        {commands, TG_GPU_COMMAND_BYTES, payload, 3},
        {commands, TG_GPU_COMMAND_BYTES, payload, TG_GPU_COMMAND_CAPTURE_BYTES - 1},
        {commands, TG_GPU_COMMAND_BYTES, payload, TG_GPU_COMMAND_CAPTURE_BYTES + 4},
        {commands, TG_GPU_COMMAND_BYTES, payload, SIZE_MAX & ~(size_t)3},
        {commands + 1, TG_GPU_COMMAND_BYTES, payload, 4},
        {commands, TG_GPU_COMMAND_BYTES, (const uint8_t *)payload + 1, 4},
        {commands, TG_GPU_COMMAND_BYTES, commands, 4},
        {commands, TG_GPU_COMMAND_BYTES, commands + TG_GPU_COMMAND_CAPTURE, 4},
        {commands, TG_GPU_COMMAND_BYTES, commands + TG_GPU_COMMAND_QMD, 4},
        {commands, TG_GPU_COMMAND_BYTES, commands + TG_GPU_COMMAND_BYTES - 4, 8},
        {commands, TG_GPU_COMMAND_BYTES, commands - 4, 8},
        {(void *)(UINTPTR_MAX & ~(uintptr_t)3), TG_GPU_COMMAND_BYTES, payload, 4},
        {commands, TG_GPU_COMMAND_BYTES, (const void *)(UINTPTR_MAX & ~(uintptr_t)3), 8},
    };
    memcpy(expected, actual, sizeof(actual));
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            assert(!tg_gpu_stage_submission_payload(bad[i].commands, bad[i].command_bytes,
                bad[i].payload, bad[i].payload_bytes, mode != 0));
            assert(memcmp(actual, expected, sizeof(actual)) == 0);
            assert(memcmp(instance, saved_instance, sizeof(instance)) == 0);
            assert(memcmp(snapshot, saved_snapshot, sizeof(snapshot)) == 0);
            ++rejected_cases;
        }
    }
    printf("Submission staging: %zu equivalent images, %zu rejected cases (host only).\n",
           valid_cases, rejected_cases);
}

int main(void)
{
    struct tg_gpu_gpfifo_entry entry;
    struct tg_gpu_identity identity;
    _Static_assert(sizeof(struct tg_gpu_status) == 904, "control ABI 31 size");
    {
        uint32_t packet[12];
        memset(packet,0xa5,sizeof(packet));
        assert(tg_gpu_build_gr_engine_packet(packet,10,UINT64_C(0x1234567000),0x12345678,true));
        assert(packet[0]==0x20010000&&packet[1]==0xb197);
        assert(packet[2]==0x80000040&&packet[3]==0x80000044);
        assert(packet[4]==0x80000451&&packet[5]==0x200406c0);
        assert(packet[6]==0x12&&packet[7]==0x34567000&&packet[8]==0x12345678);
        assert(packet[9]==0x1000f010&&packet[10]==0xa5a5a5a5);
        assert(tg_gpu_build_gr_engine_packet(packet,8,0x12004,0x87654321,false));
        assert(packet[0]==0x80000040&&packet[1]==0x80000044);
        assert(packet[2]==0x80000451&&packet[3]==0x200406c0);
        assert(!packet[4]&&packet[5]==0x12004&&packet[6]==0x87654321&&packet[7]==0x1000f010);
        memset(packet,0xa5,sizeof(packet));
        assert(!tg_gpu_build_gr_engine_packet(packet,9,0x12000,1,true));
        assert(!tg_gpu_build_gr_engine_packet(packet,7,0x12000,1,false));
        assert(!tg_gpu_build_gr_engine_packet(packet,10,0x12001,1,true));
        assert(!tg_gpu_build_gr_engine_packet(packet,10,TG_GPU_VA_LIMIT,1,true));
        for(unsigned i=0;i<12;++i)assert(packet[i]==0xa5a5a5a5);
    }
    assert(tg_gpu_fifo_has_error(1) && tg_gpu_fifo_has_error(0x100) && tg_gpu_fifo_has_error(0x10000));
    assert(!tg_gpu_fifo_has_error(0xc0000000)); /* ordinary notification events */
    assert(tg_gpu_identify(0x12e000b1, &identity));
    assert(identity.chipset == TG_GPU_CHIP_GM20B_B);
    assert(identity.major_revision == 0xb && identity.minor_revision == 1);
    assert(tg_gpu_identify(0x12b000a1, &identity));
    assert(identity.chipset == TG_GPU_CHIP_GM20B);
    assert(!tg_gpu_identify(0xffffffff, &identity));
    assert(!tg_gpu_identify(0, &identity));
    assert(tg_gpu_pbdma_owns_channel(0x2000, 0));
    assert(!tg_gpu_pbdma_owns_channel(0x2001, 0));
    assert(!tg_gpu_pbdma_owns_channel(0x3000, 0)); /* TSG, not our bare channel */
    assert(!tg_gpu_pbdma_owns_channel(0x10000004, 0)); /* idle/stale SRAM */
    assert(!tg_gpu_pbdma_owns_channel(0xa000, 0)); /* context load in progress */
    assert(tg_gpu_pbdma_owns_slot(0x2000));
    assert(tg_gpu_pbdma_owns_slot(0x3000)); /* valid single-channel TSG zero */
    assert(!tg_gpu_pbdma_owns_slot(0x3001)); /* a different TSG */
    assert(!tg_gpu_pbdma_owns_slot(0x10040001)); /* physical idle readout */
    assert(!tg_gpu_pbdma_owns_slot(0xb000)); /* TSG context load */
    assert(!tg_gpu_pbdma_owns_slot(UINT32_MAX));
    assert(tg_gpu_build_gpfifo(UINT64_C(0x1234567000), 6, false, &entry));
    assert(entry.low == 0x34567000 && entry.high == 0x00001812);
    assert(tg_gpu_build_gpfifo(UINT64_C(0x1234567000), 6, true, &entry));
    assert(entry.high == 0x80001812);
    assert(!tg_gpu_build_gpfifo(UINT64_C(0xfffffffffc), 2, false, &entry));
    assert(!tg_gpu_build_gpfifo(0x10001, 6, false, &entry));
    assert(!tg_gpu_build_gpfifo(0x10000, 0x200000, false, &entry));
    assert(!tg_gpu_build_gpfifo(0x10000, 0, false, &entry));
    assert(entry.low == 0x34567000 && entry.high == 0x80001812);
    test_mmu();
    test_report();
    test_private_channel();
    test_submission();
    test_submission_staging();
    test_execute_init();
    test_boot_bar1();
    puts("GM20B format tests passed (host only; no GPU execution).");
    return 0;
}
