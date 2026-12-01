/* ROM-free check of the shared libultra SI fallback and its scheduler contract. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test)                                                                                                    \
    do {                                                                                                               \
        if (!(test)) {                                                                                                 \
            fprintf(stderr, "SI test failed at line %d: %s\n", __LINE__, #test);                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static const uint32_t queue = UINT32_C(0x80001000), message = UINT32_C(0x12345678), tx_addr = UINT32_C(0x80002000),
                      rx_addr = UINT32_C(0xa0003000);
static uint64_t now_ns;

static uint64_t now(void *opaque) {
    (void)opaque;
    return now_ns;
}

static int32_t si(Runtime *rt, unsigned dir, uint32_t address) {
    MipsContext ctx = {0};
    ctx.gpr[4] = dir;
    ctx.gpr[5] = mips_s32(address);
    recomp_os_si_raw_start_dma(rt, &ctx);
    return (int32_t)ctx.gpr[2];
}

static bool busy(Runtime *rt) {
    MipsContext ctx = {0};
    recomp_os_si_device_busy(rt, &ctx);
    return ctx.gpr[2] != 0;
}

static void poll(Runtime *rt) {
    (void)recomp_scheduler_run(rt, 1);
}

static void finish(Runtime *rt) {
    uint32_t queued = 0;
    CHECK(busy(rt));
    poll(rt);
    CHECK(busy(rt));
    CHECK(recomp_queue_peek(rt, queue, &queued) == -1);
    now_ns += 10000; /* 10 counter ticks at 1 MHz */
    poll(rt);
    CHECK(!busy(rt));
    CHECK(recomp_queue_peek(rt, queue, &queued) == 0 && queued == message);
    CHECK(recomp_queue_recv(rt, queue, 0, RECOMP_MESG_NOBLOCK) == 0);
    poll(rt);
    CHECK(recomp_queue_peek(rt, queue, &queued) == -1);
}

static void install(Runtime *rt, const uint8_t packet[64]) {
    recomp_copy_to_ram(rt, tx_addr, packet, 64);
    CHECK(si(rt, 1, tx_addr) == 0);
    finish(rt);
}

static void read_packet(Runtime *rt, uint8_t packet[64]) {
    CHECK(si(rt, 0, rx_addr) == 0);
    finish(rt);
    for (unsigned i = 0; i < 64; i++)
        packet[i] = recomp_load8(rt, rx_addr + i);
}

int main(int argc, char **argv) {
    Runtime rt;
    CHECK(argc == 1 || argc == 3);
    const RecompClockConfig clock = {.ticks_per_second = 1000000, .now_ns = now};
    const RecompSchedulerConfig sched = {.thread_tail = UINT32_C(0x80000080)};
    const RecompIOConfig io = {.connected_mask = 1,
                               .pak_mask = 1,
                               .eeprom_size = 512,
                               .si_transfer_ticks = 10,
                               .eeprom_path = argc == 3 ? argv[1] : NULL,
                               .pak_paths = {argc == 3 ? argv[2] : NULL}};
    CHECK(recomp_runtime_init(&rt, 4u << 20, NULL, 0, NULL, 1));
    CHECK(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &sched) && recomp_io_init(&rt, &io));
    recomp_queue_create(&rt, queue, queue + 0x40, 4);
    recomp_event_bind(&rt, 5, queue, message);
    CHECK(!busy(&rt) && si(&rt, 2, tx_addr) == -1);
    recomp_store8(&rt, rx_addr - 1, 0x5a);
    recomp_store8(&rt, rx_addr + 64, 0xa5);

    uint8_t p[64] = {0xff, 1, 3, 0, 0, 0, 0, 1, 3, 0, 0, 0, 0, 0xfe};
    p[63] = 1;
    recomp_copy_to_ram(&rt, tx_addr, p, 64);
    CHECK(si(&rt, 1, tx_addr) == 0 && si(&rt, 0, rx_addr) == -1);
    recomp_store8(&rt, tx_addr + 3, 0x77); /* Submitted write is already snapshotted. */
    finish(&rt);
    read_packet(&rt, p);
    CHECK(p[2] == 3 && p[4] == 5 && p[5] == 0 && p[6] == 1 && p[8] == 0x83 && p[63] == 0);

    uint8_t pad_packet[64] = {1, 4, 1, 0, 0, 0, 0, 0xfe, [63] = 1};
    RecompPad pad = {.connected = true, .buttons = 0x9234, .stick_x = -40, .stick_y = 10};
    CHECK(recomp_input_set(&rt, 0, &pad));
    install(&rt, pad_packet);
    CHECK(si(&rt, 0, rx_addr) == 0);
    pad.buttons = 0x8000;
    CHECK(recomp_input_set(&rt, 0, &pad));
    finish(&rt);
    CHECK(recomp_load32(&rt, rx_addr + 4) == 0x34d80afe && recomp_load8(&rt, rx_addr + 3) == 0x92);
    read_packet(&rt, p);
    CHECK(p[3] == 0x80 && p[4] == 0);

    uint8_t pak_write[64] = {35, 1, 3, 0x02, 0x19, [38] = 0xfe, [63] = 1};
    for (unsigned i = 0; i < 32; i++)
        pak_write[5 + i] = (uint8_t)i;
    install(&rt, pak_write);
    /* Temporarily back up the scheduler's event FIFO, not the guest queue. */
    unsigned pending = 0;
    while (pending < 1024 && recomp_event_post(&rt, 4))
        pending++;
    CHECK(pending > 0 && pending < 1024);
    CHECK(si(&rt, 0, rx_addr) == 0);
    now_ns += 10000;
    rt.poll_io(&rt);
    CHECK(busy(&rt) && recomp_io_stats(&rt).pak_writes == 1);
    rt.poll_io(&rt);
    CHECK(busy(&rt) && recomp_io_stats(&rt).pak_writes == 1);
    poll(&rt);
    uint32_t queued;
    CHECK(!busy(&rt) && recomp_load8(&rt, rx_addr + 37) == 0x33);
    CHECK(recomp_queue_peek(&rt, queue, &queued) == 0 && queued == message);
    CHECK(recomp_queue_recv(&rt, queue, 0, RECOMP_MESG_NOBLOCK) == 0);
    CHECK(recomp_queue_peek(&rt, queue, &queued) == -1);
    uint8_t skipped[64];
    memcpy(skipped, pak_write, sizeof(skipped));
    skipped[0] |= 0x80;
    skipped[5] = 0xa5;
    install(&rt, skipped);
    read_packet(&rt, p);
    CHECK(recomp_io_stats(&rt).pak_writes == 1 && p[37] == 0);
    uint8_t pak_read[64] = {3, 33, 2, 0x02, 0x19, [38] = 0xfe, [63] = 1};
    install(&rt, pak_read);
    read_packet(&rt, p);
    CHECK(!memcmp(p + 5, pak_write + 5, 32) && p[37] == 0x33);
    pak_read[4] ^= 1;
    install(&rt, pak_read);
    read_packet(&rt, p);
    CHECK(p[5] == 0 && p[37] == 0xff);

    uint8_t eep_write[64] = {0, 0, 0, 0, 10, 1, 5, 7, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0xfe, [63] = 1};
    install(&rt, eep_write);
    read_packet(&rt, p);
    CHECK(p[16] == 0);
    read_packet(&rt, p);
    CHECK(p[16] == 0x80 && recomp_io_stats(&rt).eeprom_writes == 1);
    uint8_t eep_info[64] = {0, 0, 0, 0, 1, 3, 0, 0, 0, 0, 0xfe, [63] = 1};
    install(&rt, eep_info);
    read_packet(&rt, p);
    CHECK(p[8] == 0x80 && p[9] == 0x80);
    now_ns += 6000000;
    read_packet(&rt, p);
    CHECK(p[9] == 0);
    uint8_t eep_read[64] = {0, 0, 0, 0, 2, 8, 4, 7, [16] = 0xfe, [63] = 1};
    install(&rt, eep_read);
    read_packet(&rt, p);
    CHECK(!memcmp(p + 8, eep_write + 8, 8));

    uint8_t malformed[64] = {63, 1, 0x05, [63] = 1};
    install(&rt, malformed);
    read_packet(&rt, p);
    CHECK(p[1] == 0x41 && recomp_io_stats(&rt).eeprom_writes == 1 && recomp_io_stats(&rt).pak_writes == 1);
    CHECK(recomp_load8(&rt, rx_addr - 1) == 0x5a && recomp_load8(&rt, rx_addr + 64) == 0xa5);
    recomp_runtime_destroy(&rt);

    const RecompIOConfig large_eeprom = {.eeprom_size = 2048, .si_transfer_ticks = 10};
    CHECK(recomp_runtime_init(&rt, 4u << 20, NULL, 0, NULL, 1));
    CHECK(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &sched) && recomp_io_init(&rt, &large_eeprom));
    recomp_queue_create(&rt, queue, queue + 0x40, 4);
    recomp_event_bind(&rt, 5, queue, message);
    install(&rt, eep_info);
    read_packet(&rt, p);
    CHECK(p[8] == 0xc0 && p[9] == 0);
    eep_write[7] = eep_read[7] = 255;
    install(&rt, eep_write);
    read_packet(&rt, p);
    CHECK(p[16] == 0);
    now_ns += 6000000;
    install(&rt, eep_read);
    read_packet(&rt, p);
    CHECK(!memcmp(p + 8, eep_write + 8, 8));
    recomp_runtime_destroy(&rt);
    puts("SI packet, timing, controller, Controller Pak and EEPROM checks passed.");
    return 0;
}
