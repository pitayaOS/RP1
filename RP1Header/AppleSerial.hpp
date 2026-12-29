//
//  AppleSerial.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  What RP1Serial needs of Apple's IOSerialFamily. The classes, the events (PD_E_) and the state bits (PD_S_) are in Apple's own two headers in Apple/IOSerialFamily,
//  which have a licence of their own; the modem lines (TIOCM_) in the SDK. Tools/Header/check-kext.py compares the classes with the KDK's binary at each build.
//

#ifndef AppleSerial_hpp
#define AppleSerial_hpp

#include "../Apple/IOSerialFamily/IOSerialDriverSync.h"     // a driver of a port: every call comes from the stream object, which passes on what macOS's terminal layer asks
#include "../Apple/IOSerialFamily/IOSerialStreamSync.h"     // the port as macOS finds it. Its kind IORS232SerialStreamSync adds nothing: it is made by name

#include <sys/ttycom.h>

/// Our names for what those two headers do not have. The numbers were read in the family's published source.
namespace AppleSerial {

constexpr uint32_t kMinimumLatency = PD_OP(57) | PD_DATA_BYTE, kXOFF = PD_OP(58) | PD_DATA_BYTE, kXON = PD_OP(59) | PD_DATA_BYTE, kLineBreak = PD_OP(62) | PD_DATA_BYTE;
constexpr uint32_t kStopBits = PD_OP(60) | PD_DATA_LONG;    // half bits, as the data's size
enum : uint32_t { kNoParity = 1, kOddParity = 2, kEvenParity = 3 };                     // the data of PD_E_DATA_INTEGRITY
constexpr uint32_t kFlowStopsUs = 0x8, kFlowStopsThem = 0x10, kFlowAnyByte = 0x400;     // the data of PD_E_FLOW_CONTROL, beside TIOCM_RTS and TIOCM_CTS

} // namespace AppleSerial

#endif /* AppleSerial_hpp */
