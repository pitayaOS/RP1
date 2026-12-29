// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// cache-plugin.cpp: a QEMU plugin that writes down which memory the kernel cleans (dc cvac) and flushes (dc civac), between the lines of QEMU's own trace. QEMU has no caches, so a driver that forgets
// one of the two works there and fails on a Pi, whose PCIe does not look into them. cache-test.py holds the notes against the addresses that the USB controllers were given.
//
//   CACHE C <physical address> <length>        cleaned
//   CACHE F <physical address> <length>        cleaned and thrown away
//
// Lines of one piece are put together until the processor waits for them (dsb), which is when they count.
#include <qemu-plugin.h>
#include <glib.h>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

namespace {

constexpr uint64_t kLine = 64;
struct Piece { char kind; uint64_t at, length; };
struct Processor { std::vector<qemu_plugin_register *> x; std::vector<Piece> pieces; };
Processor gProcessors[8];

void onStart(unsigned number, void *)
{
    Processor &p = gProcessors[number % 8];
    p.x.assign(31, nullptr);
    GArray *all = qemu_plugin_get_registers();
    for (guint i = 0; i < all->len; i++) {
        const auto &one = g_array_index(all, qemu_plugin_reg_descriptor, i);
        unsigned n = 0;
        char rest = 0;
        if (one.name != nullptr && sscanf(one.name, "x%u%c", &n, &rest) == 1 && n < 31) {
            p.x[n] = one.handle;
        }
    }
    g_array_free(all, TRUE);
}

/// `what`: the register's number, and 32 for a flush
void onLine(unsigned number, void *what)
{
    Processor &p = gProcessors[number % 8];
    const auto code = reinterpret_cast<uintptr_t>(what);
    const unsigned reg = code & 31;
    const char kind = code & 32 ? 'F' : 'C';
    uint64_t address = 0, physical = 0;
    if (reg == 31 || p.x.size() != 31 || p.x[reg] == nullptr) {
        return;
    }
    GByteArray *value = g_byte_array_new();
    if (qemu_plugin_read_register(p.x[reg], value) && value->len >= 8) {
        memcpy(&address, value->data, 8);
    }
    g_byte_array_free(value, TRUE);
    address &= ~(kLine - 1);
    if (address == 0 || !qemu_plugin_translate_vaddr(address, &physical)) {
        return;
    }
    if (!p.pieces.empty() && p.pieces.back().kind == kind && p.pieces.back().at + p.pieces.back().length == physical) {
        p.pieces.back().length += kLine;
    } else {
        p.pieces.push_back({ kind, physical, kLine });
    }
}

void onBarrier(unsigned number, void *)
{
    Processor &p = gProcessors[number % 8];
    for (const Piece &one : p.pieces) {
        char text[80];
        snprintf(text, sizeof(text), "CACHE %c 0x%" PRIx64 " 0x%" PRIx64 "\n", one.kind, one.at, one.length);
        qemu_plugin_outs(text);
    }
    p.pieces.clear();
}

void onTranslation(struct qemu_plugin_tb *block, void *)
{
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(block); i++) {
        struct qemu_plugin_insn *instruction = qemu_plugin_tb_get_insn(block, i);
        uint32_t code = 0;
        qemu_plugin_insn_data(instruction, &code, 4);
        if (qemu_plugin_insn_vaddr(instruction) >> 63 == 0) {
            continue;                                           // a program's
        }
        const uint32_t operation = code & ~31u;
        if (operation == 0xd50b7a20 || operation == 0xd50b7e20) {
            const uintptr_t what = (code & 31) | (operation == 0xd50b7e20 ? 32 : 0);
            qemu_plugin_register_vcpu_insn_exec_cb(instruction, onLine, QEMU_PLUGIN_CB_R_REGS, reinterpret_cast<void *>(what));
        } else if ((code & 0xfffff0ff) == 0xd503309f) {         // dsb, of whatever kind
            qemu_plugin_register_vcpu_insn_exec_cb(instruction, onBarrier, QEMU_PLUGIN_CB_NO_REGS, nullptr);
        }
    }
}

} // namespace

extern "C" QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *, int, char **)
{
    qemu_plugin_register_vcpu_init_cb(id, onStart, nullptr);
    qemu_plugin_register_vcpu_tb_trans_cb(id, onTranslation, nullptr);
    return 0;
}
