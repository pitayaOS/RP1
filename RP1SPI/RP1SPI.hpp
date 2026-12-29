//
//  RP1SPI.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  RP1's SPI0 as a controller of Apple's SPI family (AppleARMSPIController in AppleARMPlatform). Apple's class has the queue, the devices'
//  nubs and the interface for their drivers; this one has the hardware.
//
//  The node, `raspberrypi,rp1-spi`, has the registers as RP1Access.hpp says. A child is one SPI device:
//
//    reg                 32 bytes of settings, SPI::Config. A device whose settings we cannot do gets no nub
//    allowed-commands    optional: the first bytes that a command may have. Any other command fails, with nothing sent
//    limited-commands    optional: <command first end> each. The command may only have a 24-bit address from `first` to before `end`
//    init-command        optional: sent once, before the device's driver can start
//

#ifndef RP1SPI_hpp
#define RP1SPI_hpp

#include "AppleARMSPI.hpp"
#include "SSI.hpp"

/// The tests in QEMU put a model of the hardware here.
#ifndef RP1_ACCESS
#define RP1_ACCESS "RP1Access.hpp"
#endif
#include RP1_ACCESS

class RP1SPI : public AppleARMSPIController
{
    OSDeclareDefaultStructors(RP1SPI)

public:
    bool start(IOService *provider) override;
    void free() override;

    // All of these are called with Apple's command gate closed.
    void setSPIControllerActive(bool active) override;
    bool validSPIConfig(AppleARMSPIConfig *config) override;
    void setSPIConfig(AppleARMSPIConfig *config) override;
    void setSPIPollCtl(AppleARMSPIPollCtl *control) override;
    IOReturn executeSPICommand(AppleARMSPICommand *command) override;

private:
    using Controller = SPI::Controller<RP1Access::Registers, RP1Access::Pin, RP1Access::Clock>;

    RP1Access _access;
    Controller _controller;
    UInt32 _failures;

    bool sendInitCommands(IOService *provider);
    void identify(IOService *provider);
    void report(const IORegistryEntry *device, SPI::Status status);
};

#endif /* RP1SPI_hpp */
