// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// fan-plugin.cpp: a QEMU plugin that makes PWM1's channel 3 out of the memory that stands for RP1 in qemu-test.py and ../RP1/pi/guest.py: what is written stays as it is, but the update bit
// clears itself, as in RP1 (RP1 Peripherals 3.4.5), and only then the channel works with what is in its registers: on a Pi 5 the
// fan stayed at full speed when the driver neither set the bit nor had FIFO_POP_MASK on; which of the two it needs is not known, and this is the stricter guess. The duty that counts is at 0xf0 of the block, where RP1 has nothing, for the tests. GPIO45's status shows what the channel puts out. A signal with gaps shows as high, as the driver has to look for low all the time.
// rp1=<address>: where RP1 is in the guest's memory. stuck=on: the output stays high, whatever is written; then the driver must keep full speed and say so.
#include <qemu-plugin.h>
#include <glib.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

namespace {

uint64_t gRP1 = 0x4200'0000;
bool gStuck;
pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
constexpr uint64_t kPWM = 0x9'c000, kStatus = 0xd'8058, kTaken = 0xf0;
uint32_t gGlobal, gControl, gRange, gDuty;      // what the channel works with

void put(uint64_t address, uint32_t value)
{
    GByteArray *array = g_byte_array_sized_new(4);
    g_byte_array_append(array, reinterpret_cast<const guint8 *>(&value), 4);
    qemu_plugin_write_memory_hwaddr(address, array);
    g_byte_array_free(array, TRUE);
}
uint32_t get(uint64_t address)
{
    uint32_t value = 0;
    GByteArray *array = g_byte_array_new();
    if (qemu_plugin_read_memory_hwaddr(address, array, 4) == QEMU_PLUGIN_HWADDR_OPERATION_OK && array->len >= 4) {
        memcpy(&value, array->data, 4);
    }
    g_byte_array_free(array, TRUE);
    return value;
}

void onStore(unsigned, qemu_plugin_meminfo_t info, uint64_t vaddr, void *)
{
    struct qemu_plugin_hwaddr *where = qemu_plugin_get_hwaddr(info, vaddr);
    const uint64_t address = where != nullptr ? qemu_plugin_hwaddr_phys_addr(where) : 0, pwm = gRP1 + kPWM;
    if (address < pwm || address >= pwm + 0x54) {
        return;
    }
    pthread_mutex_lock(&gLock);
    const uint32_t global = get(pwm);
    if (global >> 31) {
        put(pwm, global & ~(1u << 31));
        // A duty counts when the channel is switched on, as a Pi has shown, and later only with bit 8 and an update: whether RP1 asks for both is not known
        const bool on = !(gGlobal & 1 << 3) && (global & 1 << 3);
        gGlobal = global, gControl = get(pwm + 0x44), gRange = get(pwm + 0x48), gDuty = on || (gControl >> 8 & 1) ? get(pwm + 0x50) : gDuty;
        put(pwm + kTaken, gDuty);
    }
    const bool low = !gStuck && (gGlobal & 1 << 3) != 0 && (gControl & 0xf) == 9 && gDuty > gRange;
    put(gRP1 + kStatus, low ? 0 : 1 << 8);
    pthread_mutex_unlock(&gLock);
}

void onTranslation(struct qemu_plugin_tb *block, void *)
{
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(block); i++) {
        struct qemu_plugin_insn *instruction = qemu_plugin_tb_get_insn(block, i);
        uint32_t code = 0;
        qemu_plugin_insn_data(instruction, &code, 4);
        const bool store = (code & 0xffc00000) == 0xb9000000 || (code & 0xffe00000) == 0xb8000000 || (code & 0xffe00c00) == 0xb8200800;     // str w, as in ../Ethernet/net/gem-plugin.cpp
        if (store && qemu_plugin_insn_vaddr(instruction) >> 63) {
            qemu_plugin_register_vcpu_mem_cb(instruction, onStore, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W, nullptr);
        }
    }
}

} // namespace

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *, int count, char **arguments)
{
    for (int i = 0; i < count; i++) {
        if (strncmp(arguments[i], "rp1=", 4) == 0) {
            gRP1 = strtoull(arguments[i] + 4, nullptr, 0);
        } else if (strcmp(arguments[i], "stuck=on") == 0) {
            gStuck = true;
        } else {
            return 1;
        }
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, onTranslation, nullptr);
    return 0;
}
