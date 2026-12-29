//
//  USBControllerTests.mm
//  RP1XHCI
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs USBController/tests.hpp: the way out of the firmware's hands and the board's settings, on a model with the rules of the xHCI specification.
//

#import <XCTest/XCTest.h>
#include "USBController/tests.hpp"

@interface USBControllerTests : XCTestCase
@end

@implementation USBControllerTests

- (void)testAll
{
    XCTAssertEqual(USBControllerMain(), 0);
}

@end
