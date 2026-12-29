//
//  RP1LinkOwnTests.mm
//  RP1
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs RP1LinkOwn.hpp: RP1Link.hpp against a second model of the bridge, the MIP and RP1's table. It prints each check.
//

#import <XCTest/XCTest.h>
#include "RP1LinkOwn.hpp"

@interface RP1LinkOwnTests : XCTestCase
@end

@implementation RP1LinkOwnTests

- (void)testAll
{
    XCTAssertEqual(RP1LinkOwn(), 0);
}

@end
