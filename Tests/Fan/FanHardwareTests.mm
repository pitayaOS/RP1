//
//  FanHardwareTests.mm
//  RP1Fan
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs FanHardwareOwn.hpp: FanHardware.hpp against a model of PWM1, the pin and the sensor, clock by clock. It prints each check.
//

#import <XCTest/XCTest.h>
#include "FanHardwareOwn.hpp"

@interface FanHardwareTests : XCTestCase
@end

@implementation FanHardwareTests

- (void)testAll
{
    XCTAssertEqual(FanHardwareOwn(), 0);
}

@end
