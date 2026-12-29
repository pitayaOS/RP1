//
//  ModelAccess.hpp
//  RP1SPI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Takes the place of RP1Access.hpp in the test kext: the driver itself, on the models of SSIModel.hpp.
//

#ifndef ModelAccess_hpp
#define ModelAccess_hpp

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include "../SSIModel.hpp"
#include "../../../RP1SPI/KernelClock.hpp"
#include "../../../RP1SPI/SSI.hpp"

class RP1Access
{
public:
    using Registers = Model::Registers;
    using Pin = Model::Pin;

    using Clock = KernelClock;

    bool open(IOService *provider);             // Model.cpp
    void close() {}
    Registers registers() const { return { _board }; }
    Pin chipSelect() const { return { _board }; }

private:
    Model::Board *_board = nullptr;
};

#endif /* ModelAccess_hpp */
