//
//  LineState.hpp
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  When an interrupt of RP1 has to be acknowledged. No kernel dependencies.
//

#ifndef LineState_hpp
#define LineState_hpp

namespace RP1Chip {

/// When RP1's interrupt has to be acknowledged. A level is sent once and then held back in RP1 until its IACK is written.
struct LineState {
    bool level = false, enabled = false, owed = false;

    /// A message has come and the driver's handler is about to be called.
    void taken() { owed = level; }
    /// The handler has returned. True: write IACK now. If the handler disabled the source, the next enable does it.
    bool finished()
    {
        const bool now = owed && enabled;
        owed = owed && !now;
        return now;
    }
    /// True: write IACK after the source is enabled. Always for a level, owed or not: a message that the GIC took just as the source was
    /// disabled never reached taken(). One IACK too many does no harm, as a line that is still up sends again and the GIC holds one.
    bool enable()
    {
        enabled = true;
        owed = false;
        return level;
    }
    void disable() { enabled = false; }
};

} // namespace RP1Chip

#endif /* LineState_hpp */
