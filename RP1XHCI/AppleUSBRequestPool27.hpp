//
//  AppleUSBRequestPool27.hpp
//  RP1XHCI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The pools of requests of AppleUSBCommon, IOUSBHostFamily and AppleUSBXHCI in macOS 27.3.1 (26C91), for which Apple publishes no headers.
//  Made by Tools/XHCI/apple-classes.py from the KDK; do not edit. See AppleUSBXHCI27.hpp.
//

#ifndef AppleUSBRequestPool27_hpp
#define AppleUSBRequestPool27_hpp

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandPool.h>
#include <IOKit/IODMACommand.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleUSBHostController; class AppleUSBXHCITD;

class AppleUSBRequestPool : public IOCommandPool
{
    OSDeclareAbstractStructors(AppleUSBRequestPool)

public:
    virtual void free();
    virtual bool initWithWorkLoop(IOWorkLoop*);
    virtual IOCommand *getCommand(bool);
    virtual void returnCommand(IOCommand*);
    virtual IOReturn gatedGetCommand(IOCommand**, bool);
    virtual IOReturn gatedReturnCommand(IOCommand*);
    virtual IOCommand *allocateCommand() = 0;
    virtual IOBufferMemoryDescriptor *allocateCopyBuffer();
    virtual IODMACommand *allocateDMACommand();
    virtual void stop();
    virtual size_t getCopyBufferCapacity() const;
    virtual IOBufferMemoryDescriptor *getCopyBuffer();
    virtual void returnCopyBuffer(IOBufferMemoryDescriptor*);
    virtual IODMACommand *getDMACommand();
    virtual void returnDMACommand(IODMACommand*);
    virtual IOReturn gatedStop();
protected:
    UInt8 _appleRequestPool[0x60 - sizeof(IOCommandPool)];
};
static_assert(sizeof(AppleUSBRequestPool) == 0x60);

class AppleUSBHostRequestPool : public AppleUSBRequestPool
{
    OSDeclareAbstractStructors(AppleUSBHostRequestPool)

public:
    virtual void free();
    virtual IOBufferMemoryDescriptor *allocateCopyBuffer();
    virtual bool initWithWorkLoopAndController(IOWorkLoop*, AppleUSBHostController*);
protected:
    UInt8 _appleHostRequestPool[0x68 - 0x60];
};
static_assert(sizeof(AppleUSBHostRequestPool) == 0x68);

class AppleUSBXHCIRequestPool : public AppleUSBHostRequestPool
{
    OSDeclareDefaultStructors(AppleUSBXHCIRequestPool)

public:
    virtual void free();
    virtual IOCommand *allocateCommand();
    virtual IODMACommand *allocateDMACommand();
    virtual bool initWithWorkLoopAndController(IOWorkLoop*, AppleUSBHostController*);
    virtual void getTD();
    virtual void returnTD(AppleUSBXHCITD*);
protected:
    UInt8 _appleXHCIRequestPool[0x70 - 0x68];
};
static_assert(sizeof(AppleUSBXHCIRequestPool) == 0x70);

class AppleUSBXHCIIsochronousRequestPool : public AppleUSBXHCIRequestPool
{
    OSDeclareDefaultStructors(AppleUSBXHCIIsochronousRequestPool)

public:
    virtual IOCommand *allocateCommand();
};
static_assert(sizeof(AppleUSBXHCIIsochronousRequestPool) == 0x70);

#pragma clang diagnostic pop

#endif /* AppleUSBRequestPool27_hpp */
