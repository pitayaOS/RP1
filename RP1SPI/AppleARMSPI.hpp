//
//  AppleARMSPI.hpp
//  RP1SPI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The SPI classes of AppleARMPlatform in macOS 26.5 (25F71), for which Apple publishes no headers. Made by Tools/SPI/apple-classes.py from
//  the KDK; do not edit. The order of the methods is the order in Apple's vtables.
//

#ifndef AppleARMSPI_hpp
#define AppleARMSPI_hpp

#include <stddef.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleARMSPIDevice;
struct AppleARMSPIConfig;                       // 32 bytes, the device's `reg`: SPI::Config
struct AppleARMSPIPollCtl;
/// For a caller who does not want to wait.
struct AppleARMSPICompletion {
    void *target;
    void (*action)(void *target, void *parameter, IOReturn status, UInt64 sendLength, UInt64 receiveLength);
    void *parameter;
};

/// One transfer, an IOCommand. Both directions start at byte 0 and run at the same time. Data is behind a descriptor or a pointer.
/// The offsets were read in the code of Apple's controllers; no table in the KDK confirms them.
class AppleARMSPICommand
{
public:
    UInt8 _command[40];
    IOService *device;                          ///< The AppleARMSPIDevice it is for
    void *_dmaCommands[2];
    IOMemoryDescriptor *sendDescriptor, *receiveDescriptor;
    const UInt8 *sendBytes;
    UInt8 *receiveBytes;
    UInt64 sendLength, receiveLength;
    UInt64 sendOffset, receiveOffset;           ///< In the descriptors
    UInt64 options;                             ///< kKeepSelected
    IOReturn status;
    void *completionTarget;                     ///< nullptr: the caller waits. Else completeSPICommand() calls it
    void *_completion[2];
    UInt64 _reserved[3];

    enum : UInt64 { kKeepSelected = 1 };
};
static_assert(offsetof(AppleARMSPICommand, device) == 40);
static_assert(offsetof(AppleARMSPICommand, sendDescriptor) == 64);
static_assert(offsetof(AppleARMSPICommand, sendLength) == 96);
static_assert(offsetof(AppleARMSPICommand, status) == 136);
static_assert(offsetof(AppleARMSPICommand, completionTarget) == 144);
static_assert(sizeof(AppleARMSPICommand) == 0xc0);

class AppleARMSPIController : public IOService
{
    OSDeclareAbstractStructors(AppleARMSPIController)

public:
    virtual void free();
    virtual bool init(OSDictionary*);
    virtual bool start(IOService*);
    virtual IOWorkLoop *getWorkLoop() const;
    virtual IOReturn callPlatformFunction(OSSymbol const*, bool, void*, void*, void*, void*);
    virtual void setSPIControllerActive(bool) = 0;
    virtual bool validSPIConfig(AppleARMSPIConfig*) = 0;
    virtual void setSPIConfig(AppleARMSPIConfig*) = 0;
    virtual void setSPIPollCtl(AppleARMSPIPollCtl*) = 0;
    virtual IOReturn executeSPICommand(AppleARMSPICommand*) = 0;
    virtual void updateSPIConfig(AppleARMSPIDevice*);
    virtual IOReturn enqueueSPICommandGated(AppleARMSPICommand*);
    virtual void completeSPICommand(AppleARMSPICommand*);
    virtual AppleARMSPICommand *newSPICommand();
    virtual AppleARMSPIDevice *newDeviceWithRegistryEntry(IORegistryEntry*, IOService*);
    virtual void publishBelow(IORegistryEntry*);
    virtual IOReturn sleepActionGated(unsigned long);
    virtual AppleARMSPICommand *arbitrate(AppleARMSPICommand*);
    virtual bool compareNubName(IOService const*, OSString*, OSString**) const;

protected:
    UInt8 _apple[0xe8 - sizeof(IOService)];
};
static_assert(sizeof(AppleARMSPIController) == 0xe8);

/// What AppleARMSPIController publishes for each child of our node.
class AppleARMSPIDevice : public IOService
{
    OSDeclareDefaultStructors(AppleARMSPIDevice)

public:
    virtual bool compareName(OSString*, OSString**) const;
    virtual IOService *matchLocation(IOService*);
    virtual bool initWithRegistryEntry(IORegistryEntry*, IOService*);
    virtual IOReturn getSPIConfig(AppleARMSPIConfig*);
    virtual IOReturn setSPIConfig(AppleARMSPIConfig*);
    virtual IOReturn transferData(IOMemoryDescriptor*, void*, unsigned long long, unsigned long long, IOMemoryDescriptor*, void*, unsigned long long, unsigned long long, AppleARMSPICompletion*, unsigned long long);
    virtual IOReturn transferData(IOMemoryDescriptor*, unsigned long long, unsigned long long, IOMemoryDescriptor*, unsigned long long, unsigned long long, AppleARMSPICompletion*, unsigned long long);
    virtual IOReturn transferData(IOMemoryDescriptor*, unsigned long long, unsigned long long, void*, unsigned long long, AppleARMSPICompletion*, unsigned long long);
    virtual IOReturn transferData(void*, unsigned long long, IOMemoryDescriptor*, unsigned long long, unsigned long long, AppleARMSPICompletion*, unsigned long long);
    virtual IOReturn transferData(void*, unsigned long long, void*, unsigned long long, AppleARMSPICompletion*, unsigned long long);

protected:
    UInt8 _apple[0xe0 - sizeof(IOService)];
};
static_assert(sizeof(AppleARMSPIDevice) == 0xe0);

#pragma clang diagnostic pop

#endif /* AppleARMSPI_hpp */
