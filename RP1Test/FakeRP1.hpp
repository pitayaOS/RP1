//
//  FakeRP1.hpp
//  RP1Test
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  For QEMU, where RP1 is only memory: a thread that plays one line of RP1's interrupt block. It looks at what the base driver writes to
//  the line's MSIX_CFG aliases and at the register that raises the line, and sends a message by making the GIC's interrupt pending.
//

#ifndef FakeRP1_hpp
#define FakeRP1_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include "Spin.hpp"

class FakeRP1
{
public:
    /// `node` is RP1's own, whose interrupt n is line n; `at` is where the fake's peripherals are in memory.
    bool start(IOService *node, uint64_t at, uint32_t line, bool level, const volatile uint32_t *up)
    {
        OSSharedPtr<IOMemoryDescriptor> memory(IOMemoryDescriptor::withAddressRange(at + 0x108000, 0x4000, kIODirectionInOut, nullptr), OSNoRetain);
        _map.reset(memory ? memory->map(kIOMapWriteCombineCache) : nullptr, OSNoRetain);
        if (!_map) {
            return false;
        }
        auto words = reinterpret_cast<uint32_t *>(_map->getVirtualAddress());
        _set = words + (0x808 + 4 * line) / 4;
        _clear = words + (0xc08 + 4 * line) / 4;
        _node = node;
        _line = line;
        _level = level;
        _up = up;
        _run = true;
        thread_t thread;
        if (kernel_thread_start(&FakeRP1::play, this, &thread) != KERN_SUCCESS) {
            _run = false;
            return false;
        }
        thread_deallocate(thread);
        return true;
    }

    void stop()
    {
        while (_run) {
            _stop = true;
            IOSleep(1);
        }
    }

private:
    static void play(void *argument, wait_result_t)
    {
        auto self = static_cast<FakeRP1 *>(argument);
        bool enabled = false, held = false;
        unsigned idle = 0;
        while (!self->_stop) {
            const uint32_t clear = __atomic_exchange_n(self->_clear, 0, __ATOMIC_SEQ_CST), set = __atomic_exchange_n(self->_set, 0, __ATOMIC_SEQ_CST);
            if (clear & 1) {
                enabled = held = false;
            }
            // Memory keeps only the last write: an IACK or a test bit right after the enable hides it. They are written to open lines only.
            enabled = enabled || (set & 7) != 0;
            held = held && !(set & 4);                              // IACK
            const bool raised = self->_level ? *self->_up != 0 && !held : (set & 2) != 0;
            if (enabled && raised) {
                held = self->_level;
                self->_node->causeInterrupt(static_cast<int>(self->_line));
            }
            // It must not keep the only core from the rest of the boot.
            idle = clear != 0 || set != 0 || raised ? 0 : idle + 1;
            if (idle < 20) {
                spin(10);
            } else {
                IOSleep(1);
            }
        }
        self->_run = false;
        thread_terminate(current_thread());
    }

    OSSharedPtr<IOMemoryMap> _map;
    uint32_t *_set, *_clear;
    IOService *_node;
    uint32_t _line;
    bool _level;
    const volatile uint32_t *_up;
    volatile bool _run = false, _stop = false;
};

#endif /* FakeRP1_hpp */
