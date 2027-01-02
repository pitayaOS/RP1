//
//  AppleUSBXHCI.hpp
//  RP1XHCI
//
//  Declarations of interfaces of Apple's. Our own text here is under the Apache License 2.0; CREDITS.md says where each declaration comes from.
//
//  The classes of IOUSBHostFamily and AppleUSBXHCI in macOS 26.5 (25F71), for which Apple publishes no headers. Made by
//  Tools/XHCI/apple-classes.py from the KDK; do not edit. The order of the methods is the order in Apple's vtables. Return types are not
//  in the binaries: a method whose type we do not need says `void`, so do not call it before you have looked and added its type to
//  the script.
//

#ifndef AppleUSBXHCI_hpp
#define AppleUSBXHCI_hpp

#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOService.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleUSBHostPort; class AppleUSBHostRequest; class IOUSBHostDevice; class IOUSBHostInterface; class IOUSBHostStream;
class IOFilterInterruptEventSource; class IOInterruptEventSource; class IOBufferMemoryDescriptor;
class AppleUSBXHCIDevice; class AppleUSBXHCIEndpoint; class AppleUSBXHCIInterrupter; class AppleUSBXHCITransferRing;
class IOUSBHostPipe { public: struct StandardUSBDescriptors; };
enum tInternalUSBHostConnectionSpeed : int; enum tRegisterHubFlags : int; enum tUSBLinkState : int; enum tUSBLPMExitLatency : int;
enum tAppleUSBHostControllerFilterRequest : int;
namespace StandardUSB { struct EndpointDescriptor; struct ConfigurationDescriptor; struct HubDescriptor; struct SuperSpeedHubDescriptor; }
namespace StandardUSBXHCI { struct StandardUSBXHCITRB; struct StandardUSBXHCIProtocolCapability; enum tXHCITestMode : int; }

/// Only called, never subclassed, so its virtual methods are missing here.
class AppleUSBHostDMACommandPool : public OSObject
{
public:
    static AppleUSBHostDMACommandPool *withSpecification(IOWorkLoop *workLoop, IODMACommand::SegmentFunction segmentFunction,
                                                         unsigned int options, unsigned char addressBits,
                                                         unsigned long long maxSegmentSize, IODMACommand::MappingOptions mappingOptions,
                                                         unsigned long long maxTransferSize, unsigned int alignment,
                                                         unsigned int minimumAlignment, IOMapper *mapper);
    IODMACommand *getCommand(unsigned int alignment, unsigned int length);
    void returnCommand(IODMACommand *command);
};

class AppleUSBHostController : public IOService
{
    OSDeclareAbstractStructors(AppleUSBHostController)

public:
    struct CreatePipeArgs; struct tControllerDidTerminateArguments;
    virtual void free();
    virtual bool init(OSDictionary*);
    virtual IOReturn setProperties(OSObject*);
    virtual bool didTerminate(IOService*, unsigned int, bool*);
    virtual void systemWillShutdown(unsigned int);
    virtual void registerService(unsigned int);
    virtual bool start(IOService*);
    virtual void stop(IOService*);
    virtual bool open(IOService*, unsigned int, void*);
    virtual void close(IOService*, unsigned int);
    virtual bool handleOpen(IOService*, unsigned int, void*);
    virtual void handleClose(IOService*, unsigned int);
    virtual bool handleIsOpen(IOService const*) const;
    virtual bool terminate(unsigned int);
    virtual bool matchPropertyTable(OSDictionary*, int*);
    virtual bool attach(IOService*);
    virtual IOWorkLoop *getWorkLoop() const;
    virtual IOReturn message(unsigned int, IOService*, void*);
    virtual void PMstop();
    virtual IOReturn setPowerState(unsigned long, IOService*);
    virtual unsigned long maxCapabilityForDomainState(unsigned long);
    virtual unsigned long initialPowerStateForDomainState(unsigned long);
    virtual IOReturn powerStateWillChangeTo(unsigned long, unsigned long, IOService*);
    virtual IOReturn powerStateDidChangeTo(unsigned long, unsigned long, IOService*);
    virtual void getSystemWakeTime();
    virtual void openGated(IOService*, unsigned int, void*);
    virtual void closeGated(IOService*, unsigned int);
    virtual void controllerRegistered(void*, IOService*, IONotifier*);
    virtual void controllerRegisteredThreadCall(thread_call*);
    virtual void didTerminateThreadCall(tControllerDidTerminateArguments*);
    virtual void didTerminateThreadCallGated(IOService*, unsigned int);
    virtual void stopThreadCall(thread_call*);
    virtual void stopThreadCallCompleteGated();
    virtual void stopThreadCallGated();
    virtual void forcePower(unsigned long, unsigned int);
    virtual void getHardwareState() const;
    virtual void setPowerStateGated(unsigned long, IOService*);
    virtual void powerStateDidChangeToGated(unsigned long, unsigned long, IOService*);
    virtual IOReturn lowerOnePowerStateTo(unsigned long);
    virtual IOReturn raiseOnePowerStateTo(unsigned long);
    virtual void forcePowerGated(unsigned long, unsigned int);
    virtual void pmStopThreadCall(thread_call*);
    virtual void setPowerFloor(unsigned long);
    virtual void setPowerFloorGated(unsigned long);
    virtual void defaultPowerState() const;
    virtual void maxPowerState() const;
    virtual void applyAllTunables();
    virtual void applyTunablesData(IOMemoryDescriptor*, OSData*) const;
    virtual void tryAddressLock();
    virtual void releaseAddressLock();
    virtual IOUSBHostDevice *createDevice(tInternalUSBHostConnectionSpeed, unsigned int, unsigned int) = 0;
    virtual void destroyDevice(IOUSBHostDevice*) = 0;
    virtual void createIOUSBHostDevice(tInternalUSBHostConnectionSpeed, unsigned short, unsigned int);
    virtual void registerHub(IOUSBHostDevice*, StandardUSB::HubDescriptor const*, tRegisterHubFlags);
    virtual void registerHub(IOUSBHostDevice*, StandardUSB::SuperSpeedHubDescriptor const*);
    virtual void unregisterHub(IOUSBHostDevice*);
    virtual void registerHubGated(IOUSBHostDevice*, StandardUSB::HubDescriptor const*, tRegisterHubFlags);
    virtual void registerSuperSpeedHubGated(IOUSBHostDevice*, StandardUSB::SuperSpeedHubDescriptor const*);
    virtual void unregisterHubGated(IOUSBHostDevice*);
    virtual void createPipe(StandardUSB::EndpointDescriptor const*, StandardUSB::ConfigurationDescriptor const*, IOUSBHostDevice*, IOUSBHostInterface*);
    virtual void io(AppleUSBHostRequest*);
    virtual void abortPipe(IOUSBHostPipe*, int, IOService*);
    virtual void clearPipeStall(IOUSBHostPipe*);
    virtual void suspendPipes(IOUSBHostDevice*);
    virtual void resumePipes(IOUSBHostDevice*);
    virtual void adjustPipe(IOUSBHostPipe*, IOUSBHostPipe::StandardUSBDescriptors&);
    virtual void closePipe(IOUSBHostPipe*);
    virtual void enableStreams(IOUSBHostPipe*);
    virtual void disableStreams(IOUSBHostPipe*);
    virtual void createStream(IOUSBHostDevice*, IOUSBHostPipe*, unsigned int);
    virtual void abortStream(IOUSBHostStream*, int);
    virtual void closeStream(IOUSBHostStream*);
    virtual void enablePacketFilter(void (*)(AppleUSBHostController*, AppleUSBHostRequest*), void (*)(AppleUSBHostController*, AppleUSBHostRequest*));
    virtual void disablePacketFilter();
    virtual void filterPacket(AppleUSBHostRequest*, int, tAppleUSBHostControllerFilterRequest);
    virtual void createPipeGated(CreatePipeArgs*, IOUSBHostPipe*&) = 0;
    virtual void ioGated(AppleUSBHostRequest*) = 0;
    virtual void abortPipeGated(IOUSBHostPipe*, int, IOService*) = 0;
    virtual void clearPipeStallGated(IOUSBHostPipe*) = 0;
    virtual void suspendPipesGated(IOUSBHostDevice*) = 0;
    virtual void resumePipesGated(IOUSBHostDevice*) = 0;
    virtual void adjustPipeGated(IOUSBHostPipe*, IOUSBHostPipe::StandardUSBDescriptors&) = 0;
    virtual void closePipeGated(IOUSBHostPipe*) = 0;
    virtual void enableStreamsGated(IOUSBHostPipe*) = 0;
    virtual void disableStreamsGated(IOUSBHostPipe*) = 0;
    virtual void createStreamGated(IOUSBHostDevice*, IOUSBHostPipe*, unsigned int, IOUSBHostStream*&) = 0;
    virtual void abortStreamGated(IOUSBHostStream*, int) = 0;
    virtual void closeStreamGated(IOUSBHostStream*) = 0;
    virtual void createIOBuffer(unsigned int, unsigned long long);
    virtual IODMACommand *getDMACommand(unsigned int, unsigned int) = 0;
    virtual void returnDMACommand(IODMACommand*);
    virtual void currentMicroframe(unsigned long long&, unsigned long long&);
    virtual void referenceMicroframe(unsigned long long&, unsigned long long&);
    virtual void getCompanionPort(AppleUSBHostPort*, unsigned int);
    virtual void getCompanionController(unsigned int, unsigned char);
    virtual void allocateDownstreamBusCurrent(IOService*, unsigned int&, unsigned int&);
    virtual void getLPMExitLatency(unsigned int, tUSBLinkState, tUSBLPMExitLatency, unsigned int&);
    virtual void adjustDeviceMaxExitLatency(IOUSBHostDevice*, unsigned int);
    virtual void setMaximumPortLinkSpeed(unsigned int, tInternalUSBHostConnectionSpeed);
    virtual void getBusNumber() const;
    virtual void getCompanionControllerGated(unsigned int, unsigned char, AppleUSBHostController*&);
    virtual void allocateDownstreamBusCurrentGated(IOService*, unsigned int&, unsigned int&, int&);
    virtual void getLPMExitLatencyGated(unsigned int, tUSBLinkState, tUSBLPMExitLatency, unsigned int&);
    virtual void adjustDeviceMaxExitLatencyGated(IOUSBHostDevice*, unsigned int);
    virtual void generateBusNumber(unsigned char&);
    virtual void createPorts();
    virtual void filterOccurred(IOFilterInterruptEventSource*) = 0;
    virtual void interruptOccurred(IOInterruptEventSource*, int) = 0;
    virtual void hardwareException(unsigned int);
    virtual void hardwareExceptionThreadCall(unsigned int);
    virtual void hardwareExceptionThreadCallGated(unsigned int);
    virtual const char *stringFromHardwareException(unsigned int);
    virtual IOMapper *copyMapper();
    virtual void addMapperReference(bool);
    virtual void removeMapperReference();
    virtual void enableMapper();
    virtual void disableMapper();
    virtual void addClockReference();
    virtual void removeClockReference();
    virtual void enableClock();
    virtual void disableClock();
    virtual void serializeStatistics(void*, OSSerialize*);
    virtual void serializeStatisticsGated(OSDictionary*, OSSerialize*);
    virtual void updatePowerStatistics();
    virtual void getRawMicroFrameCount() = 0;
    virtual void makeMicroframeNumber(unsigned long long, unsigned long long) const = 0;
    virtual void generateRawReferenceMicroframe(unsigned long long&) = 0;
    virtual void getNvramOptions();
protected:
    UInt8 _apple1[0x580 - sizeof(IOService)];
};
static_assert(sizeof(AppleUSBHostController) == 0x580);

class AppleUSBXHCI : public AppleUSBHostController
{
    OSDeclareAbstractStructors(AppleUSBXHCI)

public:
    enum tCapability : int; struct XHCIPeriodicBandwidthUsage;
    virtual void free();
    virtual bool init(OSDictionary*);
    virtual bool start(IOService*);
    virtual void stopThreadCallGated();
    virtual void setPowerStateGated(unsigned long, IOService*);
    virtual IOReturn lowerOnePowerStateTo(unsigned long);
    virtual IOReturn raiseOnePowerStateTo(unsigned long);
    virtual IOUSBHostDevice *createDevice(tInternalUSBHostConnectionSpeed, unsigned int, unsigned int);
    virtual void destroyDevice(IOUSBHostDevice*);
    virtual void registerHubGated(IOUSBHostDevice*, StandardUSB::HubDescriptor const*, tRegisterHubFlags);
    virtual void registerSuperSpeedHubGated(IOUSBHostDevice*, StandardUSB::SuperSpeedHubDescriptor const*);
    virtual void io(AppleUSBHostRequest*);
    virtual void createPipeGated(AppleUSBHostController::CreatePipeArgs*, IOUSBHostPipe*&);
    virtual void ioGated(AppleUSBHostRequest*);
    virtual void abortPipeGated(IOUSBHostPipe*, int, IOService*);
    virtual void clearPipeStallGated(IOUSBHostPipe*);
    virtual void suspendPipesGated(IOUSBHostDevice*);
    virtual void resumePipesGated(IOUSBHostDevice*);
    virtual void adjustPipeGated(IOUSBHostPipe*, IOUSBHostPipe::StandardUSBDescriptors&);
    virtual void closePipeGated(IOUSBHostPipe*);
    virtual void enableStreamsGated(IOUSBHostPipe*);
    virtual void disableStreamsGated(IOUSBHostPipe*);
    virtual void createStreamGated(IOUSBHostDevice*, IOUSBHostPipe*, unsigned int, IOUSBHostStream*&);
    virtual void abortStreamGated(IOUSBHostStream*, int);
    virtual void closeStreamGated(IOUSBHostStream*);
    virtual void createIOBuffer(unsigned int, unsigned long long);
    virtual IODMACommand *getDMACommand(unsigned int, unsigned int);
    virtual void returnDMACommand(IODMACommand*);
    virtual void getCompanionPort(AppleUSBHostPort*, unsigned int);
    virtual void getLPMExitLatencyGated(unsigned int, tUSBLinkState, tUSBLPMExitLatency, unsigned int&);
    virtual void adjustDeviceMaxExitLatencyGated(IOUSBHostDevice*, unsigned int);
    virtual void createPorts();
    virtual void filterOccurred(IOFilterInterruptEventSource*);
    virtual void interruptOccurred(IOInterruptEventSource*, int);
    virtual void hardwareException(unsigned int);
    virtual void hardwareExceptionThreadCall(unsigned int);
    virtual const char *stringFromHardwareException(unsigned int);
    virtual void getRawMicroFrameCount();
    virtual void makeMicroframeNumber(unsigned long long, unsigned long long) const;
    virtual void generateRawReferenceMicroframe(unsigned long long&);
    virtual void testMode(unsigned int, StandardUSBXHCI::tXHCITestMode);
    virtual void hasCapability(tCapability);
    virtual void getSlotForDevice(IOUSBHostDevice*);
    virtual void getSlotForDevice(AppleUSBXHCIDevice*);
    virtual void getCompanionPortGated(AppleUSBHostPort*, unsigned int, AppleUSBHostPort*&);
    virtual void isochronousFilterInterrupt(IOFilterInterruptEventSource*);
    virtual void isochronousInterrupt(IOInterruptEventSource*, int);
    virtual void ioFilterInterrupt(IOFilterInterruptEventSource*);
    virtual void ioInterrupt(IOInterruptEventSource*, int);
    virtual void primaryFilterInterrupt(IOFilterInterruptEventSource*);
    virtual void primaryInterrupt(IOInterruptEventSource*, int);
    virtual void portInterrupt(StandardUSBXHCI::StandardUSBXHCITRB const*);
    virtual void manuallyProcessInterrupts();
    virtual void ringDoorbell(unsigned int, unsigned int);
    virtual void createPort(StandardUSBXHCI::StandardUSBXHCIProtocolCapability*, unsigned int, unsigned int);
    virtual IOReturn reset();
    virtual void saveState();
    virtual void restoreState();
    virtual void cacheCapabilityRegisters();
    virtual void getNextCapability(void*);
    virtual void getNextLegacyCapability(void*);
    virtual void getNextProtocolCapability(void*);
    virtual void createInternalDevice(unsigned int);
    virtual void createInternalEndpoint(AppleUSBXHCIDevice*, StandardUSB::EndpointDescriptor const*, StandardUSB::ConfigurationDescriptor const*);
    virtual void createTransferRing(AppleUSBXHCIEndpoint*, unsigned int);
    virtual void createIsochronousTransferRing(AppleUSBXHCIEndpoint*);
    virtual void createTDPool();
    virtual void createCommandRing(AppleUSBXHCIInterrupter*, unsigned int, IOMapper*);
    virtual void createRequestPool();
    virtual void createIsochronousRequestPool();
    virtual void registerPeriodicTransferRing(AppleUSBXHCITransferRing*);
    virtual void unregisterPeriodicTransferRing(AppleUSBXHCITransferRing*);
    virtual void getPeriodicBandwidthUsage();
    virtual void updateSystemPowerManagement(XHCIPeriodicBandwidthUsage);
    virtual UInt16 regRead16(unsigned long long, unsigned int);
    virtual UInt32 regRead32(unsigned long long, unsigned int);
    virtual UInt64 regRead64(unsigned long long, unsigned int);
    virtual void regWrite32(unsigned long long, unsigned int, unsigned int);
    virtual void regWrite64(unsigned long long, unsigned int, unsigned long long);
    virtual void regOr32(unsigned long long, unsigned int, unsigned int);
    virtual void regOr64(unsigned long long, unsigned int, unsigned long long);
    virtual void regAnd32(unsigned long long, unsigned int, unsigned int);
    virtual void regAnd64(unsigned long long, unsigned int, unsigned long long);
    virtual void executePendingCommands(AppleUSBXHCIDevice*);
protected:
    UInt8 _apple2[0xf20 - 0x580];
};
static_assert(sizeof(AppleUSBXHCI) == 0xf20);

#pragma clang diagnostic pop

#endif /* AppleUSBXHCI_hpp */
