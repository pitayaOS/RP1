//
//  RP1PWM.hpp
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  The header's PWM for apps: signals that RP1 makes by itself, on GPIO 12 to 15, 18 and 19. A signal belongs to the claim of its pin, so all of it is in the table of
//  pins (Pins.hpp, PWM.hpp), with the table's lock. Here are the controller's registers and the calls.
//

#ifndef RP1PWM_hpp
#define RP1PWM_hpp

#include "RP1Header.hpp"

class RP1PWM : public IOService
{
    OSDeclareDefaultStructors(RP1PWM)

public:
    /// `nub`: RP1's, which has the controller's registers at this place and has set its clock.
    static OSSharedPtr<RP1PWM> withNub(IOService *nub, unsigned memory);

    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    /// All signals end, and nobody begins one any more.
    void end();
    IOReturn set(int32_t process, const PWMSignal *wanted, size_t count);
    IOReturn stop(int32_t process, uint64_t pins);

private:
    IOReturn code(Pins::Result result) const;

    OSSharedPtr<IOService> _nub;
    unsigned _memoryIndex;
    OSSharedPtr<RP1Header> _header;
    OSSharedPtr<IOMemoryMap> _map;
    PWM::Channels<HeaderRegisters> *_channels;      ///< Under the table's lock, as all of this
    bool _runs;                                     ///< The table has them
};

class RP1PWMUserClient : public RP1HeaderClient
{
    OSDeclareDefaultStructors(RP1PWMUserClient)

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    static IOReturn interface(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn set(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    static IOReturn stop(OSObject *target, void *reference, IOExternalMethodArguments *arguments);
    using RP1HeaderClient::stop;

    OSSharedPtr<RP1PWM> _pwm;                       // held, as in RP1GPIO
};

#endif /* RP1PWM_hpp */
