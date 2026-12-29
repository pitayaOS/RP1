//
//  EdgesTests.mm
//  RP1Header
//
//  Copyright 2026 Alex Garcia
//  SPDX-License-Identifier: Apache-2.0
//
//  Runs Edges.hpp on the Mac against a model of the pins, in which the world goes on between any two accesses.
//

#import <XCTest/XCTest.h>
#include <algorithm>
#include <memory>
#include <random>
#include "../../RP1Header/Edges.hpp"
#include "PinsModel.hpp"

namespace {

constexpr uint64_t kSecond = 1000000;                   // ticks: one is a microsecond
constexpr uint32_t bit(uint32_t pin) { return 1u << pin; }

struct Connection : Edges::Listener {
    std::vector<HeaderEvent> storage = std::vector<HeaderEvent>(kGPIOEventsKept);
    std::vector<HeaderEvent> got;
    uint64_t lostInAll = 0;

    Connection() { queue = storage.data(); }
};

struct World {
    PinsModel model;
    Edges::Edges<PinsModel::Registers> edges;
    uint64_t now = 1000;

    explicit World(uint64_t second = kSecond) : edges(model.io(), second)
    {
        for (uint32_t pin = 0; pin < 28; pin++) {
            model.pad[pin] = 0x52;                      // inputs without a pull
            model.outside[pin] = PinsModel::low;
        }
        model.settle();
        edges.allOff();
        for (uint32_t pin = 0; pin < 28; pin++) {
            model.rose[pin] = model.fell[pin] = false;
            model.edges[pin] = 0;
        }
    }
    void flip(uint32_t pin) { model.setOutside(pin, model.outside[pin] == PinsModel::high ? PinsModel::low : PinsModel::high); }
    /// The interrupt comes as long as the line is up.
    unsigned serve()
    {
        unsigned times = 0;
        while (model.flagged() != 0 && times < 100) {
            edges.interrupt(++now);
            times++;
        }
        return times;
    }
    void edge(uint32_t pin)
    {
        flip(pin);
        serve();
    }
    void fetch(Connection &one, uint32_t room = kGPIOEventsAtOnce)
    {
        std::vector<HeaderEvent> events(room);
        uint64_t lost = 0;
        const uint32_t count = edges.fetch(one, events.data(), room, lost, ++now);
        one.got.insert(one.got.end(), events.begin(), events.begin() + count);
        one.lostInAll += lost;
    }
    void fetchAll(Connection &one)
    {
        while (one.count != 0) {
            fetch(one);
        }
    }
};

} // namespace

@interface EdgesTests : XCTestCase
@end

@implementation EdgesTests

// MARK: - Ordinary edges

- (void)testEdgesInOrder
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, bit(4) | bit(17), kGPIOEdgesBoth, ++world.now);
    XCTAssertEqual(world.model.interrupts, bit(4) | bit(17));
    world.edge(4);
    const uint64_t between = ++world.now;
    world.edge(17);
    world.edge(4);
    world.edge(5);                                                          // nobody watches it
    world.fetchAll(one);
    XCTAssertEqual(one.got.size(), 3u);
    const struct { uint8_t pin, level; } expected[] = { { 4, 1 }, { 17, 1 }, { 4, 0 } };
    for (size_t i = 0; i < 3 && i < one.got.size(); i++) {
        XCTAssertEqual(one.got[i].pin, expected[i].pin);
        XCTAssertEqual(one.got[i].level, expected[i].level);
        XCTAssertEqual(one.got[i].flags, 0);
        XCTAssertTrue(i == 0 ? one.got[i].time < between : one.got[i].time > between);
    }
    world.edges.off(one, Pins::kAll);
    XCTAssertEqual(world.model.interrupts, 0u);
    XCTAssertEqual(world.model.control[4], 0x9fu);
    world.edge(4);
    world.fetch(one);
    XCTAssertEqual(one.got.size(), 3u);
    XCTAssertTrue(world.model.complaints.empty());
}

- (void)testOneKindOfEdgeAndSeveralConnections
{
    World world;
    Connection rising, falling, both;
    for (Connection *one : { &rising, &falling, &both }) {
        world.edges.add(*one);
    }
    world.edges.watch(rising, bit(4), kGPIOEdgesRising, ++world.now);
    world.edges.watch(falling, bit(4), kGPIOEdgesFalling, ++world.now);
    world.edges.watch(both, bit(4), kGPIOEdgesBoth, ++world.now);
    for (int i = 0; i < 10; i++) {
        world.edge(4);
    }
    // A pulse that is over before anybody looks: whoever watches the pin hears of it, as its own edge may be in there
    world.flip(4);
    world.flip(4);
    world.serve();
    for (Connection *one : { &rising, &falling, &both }) {
        world.fetchAll(*one);
        XCTAssertEqual(one->got.size(), one == &both ? 11u : 6u);
        XCTAssertEqual(one->got.back().flags, kEventMerged);
        XCTAssertEqual(one->got.back().level, 0);
    }
    for (int i = 0; i < 5; i++) {
        XCTAssertTrue(rising.got[i].level == 1 && rising.got[i].flags == 0);
        XCTAssertTrue(falling.got[i].level == 0 && falling.got[i].flags == 0);
    }
    // One stops; the others go on
    world.edges.off(both, bit(4));
    world.edge(4);
    XCTAssertEqual(both.count, 0u);
    XCTAssertEqual(rising.count, 1u);
    world.edges.offForAll(bit(4));
    XCTAssertEqual(world.model.interrupts, 0u);
    world.edges.remove(rising);
    world.edges.remove(both);
    world.edges.watch(falling, bit(4), kGPIOEdgesBoth, ++world.now);
    world.edge(4);
    XCTAssertEqual(rising.count, 1u);
    XCTAssertEqual(falling.count, 1u);
}

- (void)testAnOldNoteIsNoEdge
{
    for (bool notes : { false, true }) {
        World world;
        world.model.notesWhileMasked = notes;
        world.model.control[4] |= 0xffu << 20;                              // somebody's masks from before
        Connection one;
        world.edges.add(one);
        world.edge(4);                                                      // before it is watched
        world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
        XCTAssertEqual(world.serve(), 0u);
        XCTAssertEqual(one.count, 0u);
        XCTAssertEqual(world.model.control[4] >> 20 & 0xff, 3u);
        world.edge(4);
        world.fetchAll(one);
        XCTAssertEqual(one.got.size(), 1u);
        XCTAssertTrue(one.got[0].level == 0 && one.got[0].flags == 0);
    }
}

- (void)testALinkThatIsGoneAndAPinThatNobodyWatches
{
    World world;
    Connection one;
    world.edges.add(one);
    struct Dead {
        uint32_t read(uint32_t) const { return ~0u; }
        void write(uint32_t, uint32_t) const { XCTFail(@"it writes to a dead link"); }
    };
    Edges::Edges<Dead> dead { Dead(), kSecond };
    dead.interrupt(5);
    world.model.control[6] |= 3 << 20;
    world.model.interrupts = bit(6);
    world.flip(6);
    XCTAssertEqual(world.serve(), 1u);
    XCTAssertEqual(world.model.interrupts, 0u);
}

// MARK: - The world goes on

/// The wire changes 0 to 3 times just before each access of each call. Nothing may get lost without a word.
- (void)testEdgesAtEveryMoment
{
    enum Path { interrupt, watchAgain, fetchAfterLoss, resume, firstWatch, kPaths };
    for (bool notes : { false, true }) {
        for (int path = 0; path < kPaths; path++) {
            for (int startFlips = 0; startFlips < 4; startFlips++) {
                bool reached = true;
                for (unsigned moment = 0; reached; moment++) {
                    for (int changes = 1; changes <= 3; changes++) {
                        World world;
                        world.model.notesWhileMasked = notes;
                        Connection one, second;
                        world.edges.add(one);
                        world.edges.add(second);
                        if (path != firstWatch) {
                            world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
                        }
                        if (path == fetchAfterLoss) {
                            for (uint32_t i = 0; i < kGPIOEventsKept + 1; i++) {
                                world.now += 200;
                                world.edge(4);
                            }
                        } else if (path == resume) {
                            while (world.edges.nextEnd() == 0) {
                                world.edge(4);
                            }
                            world.fetchAll(one);
                            world.now = world.edges.nextEnd();
                        }
                        for (int i = 0; i < startFlips; i++) {
                            world.flip(4);
                        }
                        one.got.clear();
                        const uint32_t edgesBefore = world.model.edges[4] - static_cast<uint32_t>(path == firstWatch ? 0 : startFlips);
                        unsigned accesses = 0;
                        bool done = false;
                        uint32_t atReset = world.model.edges[4], resets = 0;
                        world.model.watch = [&](uint32_t at) {
                            if (at == PinsModel::kIO + 0x2000 + 8 * 4 + 4 && ++resets == (path == firstWatch ? 2 : 1)) {     // the first of a watch() are the masks
                                atReset = world.model.edges[4];
                            }
                        };
                        world.model.before = [&] {
                            if (!done && accesses++ == moment) {
                                done = true;
                                for (int i = 0; i < changes; i++) {
                                    world.flip(4);
                                }
                            }
                        };
                        switch (path) {
                        case interrupt: world.edges.interrupt(++world.now); break;
                        case watchAgain: world.edges.watch(second, bit(4), kGPIOEdgesBoth, ++world.now); break;
                        case fetchAfterLoss: world.fetch(one); break;
                        case resume: world.edges.resume(++world.now); break;
                        case firstWatch: world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now); break;
                        }
                        reached = done;
                        world.model.before = nullptr;
                        if (!reached && path != fetchAfterLoss) {
                            break;
                        }
                        world.serve();
                        world.fetchAll(one);
                        const uint32_t edges = world.model.edges[4] - edgesBefore;
                        const bool wire = world.model.levelOf(4);
                        uint32_t merged = 0, found = 0;
                        for (size_t i = 0; i < one.got.size(); i++) {
                            merged += (one.got[i].flags & kEventMerged) != 0;
                            found += (one.got[i].flags & kEventFound) != 0;
                            if (i > 0 && one.got[i].flags == 0 && path != fetchAfterLoss) {
                                XCTAssertNotEqual(one.got[i].level, one.got[i - 1].level, @"path %d moment %u changes %d", path, moment, changes);
                            }
                        }
                        if (!one.got.empty()) {
                            XCTAssertEqual(one.got.back().level, wire, @"path %d start %d moment %u changes %d", path, startFlips, moment, changes);
                        } else {
                            // Nothing told: then the level is the one that it knows
                            XCTAssertEqual(wire, (one.known & bit(4)) != 0, @"path %d start %d moment %u changes %d", path, startFlips, moment, changes);
                        }
                        XCTAssertEqual(world.model.flagged(), 0u);
                        if (path == resume || path == firstWatch) {
                            // From the reset on every edge counts, as if it had always been watched; what was before is at most found
                            const uint32_t since = world.model.edges[4] - atReset, told = static_cast<uint32_t>(one.got.size()) - found;
                            XCTAssertTrue(told <= since && (told == since || merged != 0), @"path %d start %d moment %u changes %d: %u edges, %u events", path, startFlips, moment, changes, since,
                                          told);
                            XCTAssertTrue(merged == 0 || told < since, @"path %d start %d moment %u changes %d: merged without need", path, startFlips, moment, changes);
                            XCTAssertTrue(found <= (path == resume ? 1u : 0u));
                        }
                        if (path == fetchAfterLoss) {
                            // It has no access to registers, so nothing can come between. What was noted already comes afterwards, as an edge
                            XCTAssertEqual(accesses, 0u);
                            const size_t rest = one.got.size() - kGPIOEventsAtOnce;
                            std::vector<HeaderEvent> last;
                            for (const HeaderEvent &event : one.got) {
                                if (event.flags != 0 || !last.empty()) {
                                    last.push_back(event);
                                }
                            }
                            XCTAssertTrue(rest > 0);
                            XCTAssertEqual(last.size(), startFlips == 0 ? 1u : 2u);
                            XCTAssertEqual(last[0].flags, kEventFound | kEventAfterLoss);
                            if (startFlips != 0) {
                                XCTAssertEqual(last.back().flags, startFlips == 1 ? 0 : kEventMerged);
                            }
                            break;
                        }
                        if (path == interrupt || path == watchAgain) {
                            // Two changes between two accesses of ours, just before the reset, cannot be seen by anybody. All else is told
                            const uint32_t told = static_cast<uint32_t>(one.got.size());
                            const bool beforeReset = moment == (path == interrupt ? 2u : 1u);
                            XCTAssertTrue(told <= edges);
                            XCTAssertTrue(told == edges || merged != 0 || (beforeReset && changes >= 2),
                                          @"path %d start %d moment %u changes %d: %u edges, %u events", path, startFlips, moment, changes, edges, told);
                            XCTAssertTrue(merged == 0 || told < edges, @"path %d start %d moment %u changes %d: merged without need", path, startFlips, moment, changes);
                            XCTAssertTrue(found == 0 || (path == watchAgain && beforeReset), @"path %d start %d moment %u changes %d: found, and not only where the reset took the note", path, startFlips, moment, changes);
                            XCTAssertTrue(edges == 0 || told != 0 || changes == 2);
                        }
                    }
                }
            }
        }
    }
}

- (void)testAnythingAtAnyMoment
{
    std::mt19937 random(7);
    for (int round = 0; round < 300; round++) {
        World world;
        Connection one, two;
        world.edges.add(one);
        world.edges.add(two);
        const uint32_t pins = bit(4) | bit(5) | bit(6);
        world.edges.watch(one, pins, kGPIOEdgesBoth, ++world.now);
        world.model.before = [&, busy = false]() mutable {
            if (!busy && random() % 8 == 0) {
                busy = true;
                world.flip(4 + random() % 3);
                busy = false;
            }
        };
        for (int step = 0; step < 400; step++) {
            world.now += random() % 300;
            switch (random() % 8) {
            case 0: world.edges.watch(two, bit(4 + random() % 3), 1 + random() % 3, ++world.now); break;
            case 1: world.edges.off(two, bit(4 + random() % 3)); break;
            case 2: world.fetch(one, 1 + random() % 3); break;
            case 3: world.fetch(two); break;
            default:
                if (world.model.flagged() != 0) {
                    world.edges.interrupt(++world.now);
                }
            }
        }
        world.model.before = nullptr;
        world.serve();
        world.fetchAll(one);
        uint64_t last = 0;
        int level[28];
        std::fill(level, level + 28, 0);
        for (const HeaderEvent &event : one.got) {
            XCTAssertTrue(event.time >= last);
            last = event.time;
            XCTAssertTrue((event.flags & kEventMerged) != 0 || event.level != level[event.pin]);
            level[event.pin] = event.level;
        }
        for (uint32_t pin : { 4, 5, 6 }) {
            XCTAssertEqual(level[pin], world.model.levelOf(pin));
        }
        XCTAssertEqual(one.lostInAll, 0u);
        XCTAssertTrue(world.model.complaints.empty());
    }
}

// MARK: - A full queue

- (void)testAFullQueue
{
    for (uint32_t extra : { 1u, 2u, 3u, 10u }) {
        for (uint32_t kind : { kGPIOEdgesBoth, kGPIOEdgesRising, kGPIOEdgesFalling }) {
            World world;
            Connection lazy, busy;
            world.edges.add(lazy);
            world.edges.add(busy);
            world.edges.watch(lazy, bit(4) | bit(5), kind, ++world.now);
            world.edges.watch(busy, bit(4), kGPIOEdgesBoth, ++world.now);
            const auto edges = [&](uint32_t pin, uint32_t count) {
                for (uint32_t i = 0; i < count; i++) {
                    world.now += 200;
                    world.edge(pin);
                    world.fetchAll(busy);
                }
            };
            uint32_t made = 0;
            while (lazy.count < kGPIOEventsKept) {
                edges(4, 1);
                made++;
            }
            edges(4, extra);
            edges(5, 1);
            const uint32_t level = world.model.levelOf(4), known = lazy.storage[(lazy.first + kGPIOEventsKept - 1) % kGPIOEventsKept].level;
            const auto wants = [&](uint32_t to) { return (kind & (to ? kGPIOEdgesRising : kGPIOEdgesFalling)) != 0; };
            const uint32_t lostOf4 = kind == kGPIOEdgesBoth ? extra : (extra + (level == wants(1))) / 2;
            world.fetch(lazy);
            XCTAssertEqual(lazy.lostInAll, lostOf4 + wants(1), @"extra %u kind %u", extra, kind);
            world.fetchAll(lazy);
            std::vector<HeaderEvent> after(lazy.got.begin() + kGPIOEventsKept, lazy.got.end());
            const bool found4 = level != known && wants(level), found5 = wants(1);
            XCTAssertEqual(after.size(), static_cast<size_t>(found4) + found5, @"extra %u kind %u", extra, kind);
            for (size_t i = 0; i < after.size(); i++) {
                XCTAssertEqual(after[i].flags, kEventFound | (i == 0 ? kEventAfterLoss : 0));
                XCTAssertEqual(after[i].level, after[i].pin == 4 ? level : 1u);
            }
            for (uint32_t i = 0; i < kGPIOEventsKept; i++) {
                XCTAssertEqual(lazy.got[i].flags, 0, @"what was there stays");
            }
            // The next one is an ordinary one again, and says the loss only if nobody has said it yet
            const size_t before = lazy.got.size();
            edges(4, 2);
            world.fetchAll(lazy);
            XCTAssertTrue(lazy.got.size() > before);
            XCTAssertEqual(lazy.got[before].flags, after.empty() && lostOf4 + wants(1) != 0 ? kEventAfterLoss : 0);
            XCTAssertEqual(lazy.lostInAll, lostOf4 + wants(1));
            XCTAssertEqual(busy.got.size(), made + extra + 2);
            for (const HeaderEvent &event : busy.got) {
                XCTAssertEqual(event.flags, 0, @"the other connection notices nothing");
            }
        }
    }
}

// MARK: - A pin that never rests

- (void)testWhatIsAlwaysFine
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
    for (uint32_t i = 0; i < 2000; i++) {                                   // at once
        world.edge(4);
        world.now--;
    }
    world.fetchAll(one);
    XCTAssertEqual(world.edges.nextEnd(), 0u);
    XCTAssertEqual(one.got.size(), 2000u);
    world.now += kSecond;
    for (uint32_t i = 0; i < 100000; i++) {                                 // 10,000 a second for ten seconds
        world.now += 99;
        world.edge(4);
        if (one.count > 100) {
            world.fetchAll(one);
            world.now--;
        }
    }
    world.fetchAll(one);
    XCTAssertEqual(world.edges.nextEnd(), 0u);
    XCTAssertEqual(one.got.size(), 102000u);
}

- (void)testAPauseAndItsEnd
{
    for (int odd : { 0, 1 }) {
        for (uint32_t kind : { kGPIOEdgesBoth, kGPIOEdgesRising, kGPIOEdgesFalling }) {
            World world;
            Connection one, other;
            world.edges.add(one);
            world.edges.add(other);
            world.edges.watch(one, bit(4), kind, ++world.now);
            world.edges.watch(other, bit(4) | bit(5), kGPIOEdgesFalling, ++world.now);
            const uint64_t start = world.now;
            uint32_t edges = 0;
            for (; world.edges.nextEnd() == 0 && edges < 5000; edges++) {
                world.now += 9;                                             // 100,000 a second
                world.edge(4);
            }
            XCTAssertTrue(edges > 2000 && edges < 2500);
            XCTAssertTrue(world.edges.takeNews());
            XCTAssertFalse(world.edges.takeNews());
            XCTAssertEqual(world.model.interrupts, bit(5), @"it does not interrupt any more");
            for (Connection *listener : { &one, &other }) {
                world.fetchAll(*listener);
                XCTAssertTrue((listener->got.back().flags & kEventTooMany) != 0, @"everybody hears of it");
                XCTAssertEqual(listener->got.back().level, world.model.levelOf(4));
            }
            const uint64_t end = world.edges.nextEnd();
            XCTAssertEqual((end - start) / kSecond, 1u, @"when the second is over");
            XCTAssertTrue(end >= world.now + 200000, @"and all is there again");
            const size_t before = one.got.size(), otherBefore = other.got.size();
            const uint32_t knew = one.got.back().level;
            for (int i = 0; i < 1000 + odd; i++) {
                world.edge(4);
            }
            world.edge(5);                                                  // the other pins go on
            world.edge(5);
            world.edges.resume(end - 1);
            world.fetchAll(one);
            world.fetchAll(other);
            XCTAssertEqual(one.got.size(), before);
            XCTAssertEqual(other.got.size(), otherBefore + 1);
            XCTAssertEqual(one.lostInAll, 0u);
            // Switching it off and on does not help
            world.now = end;
            world.edges.resume(end);
            XCTAssertEqual(world.edges.nextEnd(), 0u);
            world.fetchAll(one);
            const uint32_t level = world.model.levelOf(4);
            const bool found = level != knew && (kind & (level ? kGPIOEdgesRising : kGPIOEdgesFalling)) != 0;
            XCTAssertEqual(one.got.size(), before + found);
            if (found) {
                XCTAssertEqual(one.got.back().flags, kEventFound);
                XCTAssertEqual(one.got.back().level, level);
            }
            const size_t resumed = one.got.size();
            world.edge(4);
            world.edge(4);
            world.fetchAll(one);
            XCTAssertEqual(one.got.size(), resumed + (kind == kGPIOEdgesBoth ? 2 : 1), @"and it goes on");
        }
    }
}

- (void)testOffAndOnDoesNotRefill
{
    World world;
    Connection one;
    world.edges.add(one);
    uint32_t edges = 0;
    for (; world.edges.nextEnd() == 0 && edges < 5000; edges++) {
        world.edges.watch(one, bit(4), kGPIOEdgesBoth, world.now);
        world.edge(4);
        world.fetchAll(one);
        if (world.edges.nextEnd() == 0) {
            world.edges.off(one, bit(4));
        }
    }
    XCTAssertTrue(edges > 2000 && edges < 2100);
    world.edges.off(one, bit(4));
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, world.now);
    world.edge(4);
    XCTAssertNotEqual(world.edges.nextEnd(), 0u);
}

- (void)testTheLimitOfAllPinsTakesTheBusiest
{
    World world;
    Connection one;
    world.edges.add(one);
    const uint32_t noisy = 0xff0, quiet = bit(20);
    world.edges.watch(one, noisy | quiet, kGPIOEdgesBoth, ++world.now);
    uint32_t quietEdges = 0;
    for (uint32_t i = 0; i < 20000; i++) {
        world.now += 25;                                                    // each noisy pin 5,000 a second, all together 40,000
        world.edge(4 + i % 8);
        if (i % 100 == 0) {
            world.edge(20);
            quietEdges++;
        }
        world.fetchAll(one);
    }
    uint32_t tooMany = 0, ofQuiet = 0;
    for (const HeaderEvent &event : one.got) {
        if (event.flags & kEventTooMany) {
            tooMany++;
            XCTAssertTrue((noisy & bit(event.pin)) != 0, @"not the quiet one");
        }
        ofQuiet += event.pin == 20;
    }
    XCTAssertTrue(tooMany >= 4 && tooMany <= 8, @"%u", tooMany);
    XCTAssertEqual(ofQuiet, quietEdges);
    XCTAssertEqual(world.model.interrupts & quiet, quiet);
    XCTAssertEqual(static_cast<uint32_t>(__builtin_popcount(world.model.interrupts & noisy)), 8 - tooMany);
}

- (void)testAQuietPinDoesNotPayForOthers
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, 0xff0 | bit(20), kGPIOEdgesBoth, ++world.now);
    const uint64_t now = ++world.now;
    for (uint32_t i = 0; i < 4000; i++) {                                   // all at once, 500 for each: exactly what is allowed
        world.flip(4 + i % 8);
        world.edges.interrupt(now);
        world.fetchAll(one);
    }
    XCTAssertEqual(world.edges.nextEnd(), 0u);
    world.flip(20);
    world.edges.interrupt(now);
    XCTAssertNotEqual(world.edges.nextEnd(), 0u);
    XCTAssertEqual(world.model.interrupts & bit(20), bit(20));
    world.fetchAll(one);
    XCTAssertEqual(one.got.back().pin, 20);
    XCTAssertEqual(one.got.back().flags, 0);
    XCTAssertEqual(one.got[one.got.size() - 2].flags, kEventTooMany);
}

/// A pin that gives an edge now and then, beside others that together are too many: never the quiet one, whatever its moment, and one pause is enough each time.
- (void)testTheBusiestInEveryPhase
{
    const struct { uint32_t pins, distance; unsigned most; } loads[] = { { 8, 25, 6 }, { 3, 43, 1 }, { 4, 44, 1 } };     // microseconds between two edges of all together
    for (const auto &load : loads) {
        for (uint32_t phase = 0; phase < 100; phase += 9) {
            World world;
            Connection one;
            world.edges.add(one);
            const uint32_t noisy = (bit(load.pins) - 1) << 4;
            world.edges.watch(one, noisy | bit(20), kGPIOEdgesBoth, ++world.now);
            uint32_t quiet = 0;
            const uint64_t start = world.now;
            uint64_t firstPause = 0, lastPause = 0;
            unsigned pauses = 0;
            for (uint32_t i = 0; world.now < start + 2000000; i++) {
                world.now += load.distance - 1;
                world.edge(4 + i % load.pins);
                if (i % 100 == phase) {
                    world.edge(20);
                    world.now--;
                    quiet++;
                }
                world.fetchAll(one);
                for (const HeaderEvent &event : one.got) {
                    if ((event.flags & kEventTooMany) != 0) {
                        XCTAssertNotEqual(event.pin, 20, @"%u pins, %u us, phase %u", load.pins, load.distance, phase);
                        pauses++;
                        firstPause = firstPause == 0 ? event.time : firstPause;
                        lastPause = event.time;
                    }
                    quiet -= event.pin == 20;
                }
                one.got.clear();
                if (firstPause != 0 && world.now > firstPause + 100000) {
                    break;
                }
            }
            XCTAssertEqual(quiet, 0u);
            XCTAssertTrue(pauses >= 1);
            XCTAssertTrue(pauses <= load.most, @"%u pauses, the last one %llu us after the first", pauses, lastPause - firstPause);
        }
    }
}

- (void)testTheLimitOfOnePin
{
    for (uint64_t second : { 1000000ull, 24000000ull, 54000000ull }) {
        const uint64_t microsecond = second / 1000000;
        for (uint32_t distance : { 99, 92, 81 }) {                          // 10,100 a second are too many after a long time, 12,300 just before a second is over
            World world(second);
            Connection one;
            world.edges.add(one);
            world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
            const uint64_t start = world.now;
            uint32_t edges = 0;
            while (world.edges.nextEnd() == 0 && edges < 400000) {
                world.now += distance * microsecond - 1;
                world.edge(4);
                edges++;
                world.fetchAll(one);
                world.now -= one.got.empty() ? 0 : 1;
                one.got.clear();
            }
            XCTAssertTrue(edges < 400000, @"%u us, clock %llu", distance, second);
            const uint64_t end = world.edges.nextEnd();
            XCTAssertTrue(end - world.now >= second / 5, @"all is there again when it goes on");
            XCTAssertTrue(end - world.now <= second * 6 / 5);
            XCTAssertTrue(end > start);
        }
    }
}

- (void)testSwitchingAnewMakesNoDebt
{
    World world;
    Connection one, other;
    world.edges.add(one);
    world.edges.add(other);
    world.edges.watch(other, bit(5), kGPIOEdgesBoth, ++world.now);
    for (uint32_t i = 0; i < 100000; i++) {
        world.now += 10;
        world.edges.watch(one, bit(4), kGPIOEdgesBoth, world.now);
        world.edge(4);
        if (world.edges.nextEnd() != 0) {
            XCTAssertTrue(world.edges.nextEnd() - world.now <= kSecond * 6 / 5);
        }
        world.fetchAll(one);
        one.got.clear();
        world.edges.off(one, bit(4));
    }
    world.now += 100;
    world.edge(5);
    world.fetchAll(other);
    XCTAssertEqual(other.got.size(), 1u);
    XCTAssertEqual(other.got[0].flags, 0, @"another pin does not pay for it");
    world.now += kSecond;                                                   // and after a rest all is there again
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, world.now);
    for (uint32_t i = 0; i < 2000; i++) {
        world.edge(4);
        world.now--;
        world.fetchAll(one);
    }
    XCTAssertEqual(world.edges.nextEnd(), 0u);
}

/// Pins that are switched off and on all the time, alone too many or only together: another pin never pays, whenever its edge comes.
- (void)testSwitchingAnewCostsNobodyElse
{
    for (uint32_t pins : { 1u, 3u, 4u }) {
        for (uint64_t round : { 15, 25, 35, 45, 60, 110, 120, 130 }) {
            World world;
            Connection one, other;
            world.edges.add(one);
            world.edges.add(other);
            const uint32_t noisy = (bit(pins) - 1) << 4;
            world.edges.watch(other, bit(20), kGPIOEdgesBoth, ++world.now);
            uint32_t edges = 0;
            uint64_t next = world.now + 777;
            const auto rest = [&](uint64_t time) {                          // the quiet pin may come at any point of a round
                world.now += time;
                if (world.now >= next) {
                    next = world.now + 4973;
                    world.edge(20);
                    edges++;
                }
            };
            for (const uint64_t start = world.now; world.now < start + 3 * kSecond;) {
                world.edges.watch(one, noisy, kGPIOEdgesBoth, world.now);
                rest(round / 3);
                for (uint32_t pin = 4; pin < 4 + pins; pin++) {
                    world.edge(pin);
                }
                rest(round / 3);
                world.edges.off(one, noisy);
                rest(round / 3);
                if (world.edges.nextEnd() != 0 && world.now >= world.edges.nextEnd()) {
                    world.edges.resume(world.now);
                }
                one.count = 0;
                world.fetchAll(other);
            }
            XCTAssertEqual(other.got.size(), edges, @"%u pins, %llu us", pins, round);
            for (const HeaderEvent &event : other.got) {
                XCTAssertEqual(event.flags, 0, @"%u pins, %llu us", pins, round);
            }
        }
    }
}

- (void)testAPauseOutlastsSwitchingOff
{
    World world;
    Connection one, late;
    world.edges.add(one);
    world.edges.add(late);
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
    while (world.edges.nextEnd() == 0) {
        world.edge(4);
    }
    const uint64_t end = world.edges.nextEnd();
    world.edges.remove(one);
    XCTAssertEqual(world.edges.nextEnd(), 0u);
    XCTAssertTrue(world.edges.takeNews());
    world.edges.watch(late, bit(4), kGPIOEdgesBoth, ++world.now);
    XCTAssertTrue(world.edges.takeNews(), @"the clock has to be set again");
    XCTAssertEqual(world.edges.nextEnd(), end);
    XCTAssertEqual(world.model.interrupts, 0u);
    world.fetchAll(late);
    XCTAssertTrue(late.got.size() == 1 && late.got[0].flags == kEventTooMany);
    world.edges.off(late, bit(4));
    world.now = end;
    world.edges.watch(late, bit(4), kGPIOEdgesBoth, world.now);             // the second is over
    XCTAssertEqual(world.edges.nextEnd(), 0u);
    world.edge(4);
    world.fetchAll(late);
    XCTAssertTrue(late.got.size() == 2 && late.got[1].flags == 0);
}

- (void)testWhoWasBusyEarlierIsNotTheBusiest
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, 0xf0, kGPIOEdgesBoth, ++world.now);
    for (uint32_t i = 0; i < 25000; i++) {
        world.now += 199;
        world.edge(4);
        world.fetchAll(one);
    }
    one.got.clear();
    for (uint32_t i = 0; world.edges.nextEnd() == 0 && i < 100000; i++) {
        world.now += 42;
        world.edge(5 + i % 3);
        if (i % 1000 == 0) {
            world.edge(4);
        }
        world.fetchAll(one);
    }
    const size_t pauses = static_cast<size_t>(std::count_if(one.got.begin(), one.got.end(), [](const HeaderEvent &event) { return (event.flags & kEventTooMany) != 0; }));
    const auto paused = std::find_if(one.got.begin(), one.got.end(), [](const HeaderEvent &event) { return (event.flags & kEventTooMany) != 0; });
    XCTAssertEqual(pauses, 1u);
    XCTAssertTrue(paused != one.got.end() && paused->pin != 4);
}

- (void)testWhoComesDuringAPauseIsTold
{
    for (bool withEdge : { false, true }) {
        for (bool ownServe : { false, true }) {
            World world;
            Connection one, late;
            world.edges.add(one);
            world.edges.add(late);
            world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
            const uint64_t now = world.now;
            for (uint32_t i = 0; i < 2000; i++) {
                world.flip(4);
                world.edges.interrupt(now);
                world.fetchAll(one);
            }
            XCTAssertEqual(world.edges.nextEnd(), 0u);
            world.flip(4);                                                  // one too many: seen by the interrupt, or by the call itself
            if (!ownServe) {
                world.edges.interrupt(now);
                world.flip(4);
            }
            world.edges.watch(late, bit(4), kGPIOEdgesRising, now);
            XCTAssertNotEqual(world.edges.nextEnd(), 0u);
            world.fetchAll(late);
            XCTAssertEqual(late.got.size(), 1u);
            XCTAssertEqual(late.got[0].flags, kEventTooMany);
            XCTAssertEqual(late.got[0].level, world.model.levelOf(4));
            const bool level = world.model.levelOf(4);
            world.edge(4);
            if (!withEdge) {
                world.edge(4);
            }
            world.edges.resume(world.edges.nextEnd());
            world.fetchAll(late);
            const bool found = withEdge && !level;
            XCTAssertEqual(late.got.size(), 1u + found);
        }
    }
}

- (void)testAnotherKindOfEdges
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, bit(4), kGPIOEdgesRising, ++world.now);
    world.edge(4);
    world.edge(4);                                                          // not asked for
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);
    world.edges.watch(one, bit(4), kGPIOEdgesBoth, ++world.now);            // the same again changes nothing
    world.edge(4);
    world.fetchAll(one);
    XCTAssertEqual(one.got.size(), 3u);
    XCTAssertTrue(one.got[1].level == 0 && one.got[1].flags == kEventFound);
    XCTAssertTrue(one.got[2].level == 1 && one.got[2].flags == 0);
}

- (void)testAConnectionThatEndsWhileItWatches
{
    World world;
    Connection one, two;
    world.edges.add(one);
    world.edges.add(two);
    world.edges.watch(one, bit(4) | bit(5), kGPIOEdgesBoth, ++world.now);
    world.edges.watch(two, bit(5), kGPIOEdgesBoth, ++world.now);
    world.model.writes.clear();
    world.edges.off(one, bit(9));
    world.edges.offForAll(0);
    XCTAssertTrue(world.model.writes.empty());
    world.edges.remove(one);
    XCTAssertEqual(world.model.interrupts, bit(5));
    world.edge(4);
    world.edge(5);
    XCTAssertEqual(one.count, 0u);
    XCTAssertEqual(two.count, 1u);
    world.edges.remove(two);
    XCTAssertEqual(world.model.interrupts, 0u);
    XCTAssertEqual(world.model.control[5], 0x9fu);
}

- (void)testAPauseWithAFullQueue
{
    World world;
    Connection one;
    world.edges.add(one);
    world.edges.watch(one, bit(4) | bit(5), kGPIOEdgesBoth, ++world.now);
    for (uint32_t i = 0; i < kGPIOEventsKept; i++) {
        world.now += 200;
        world.edge(5);
    }
    while (world.edges.nextEnd() == 0) {
        world.edge(4);
    }
    if (world.model.levelOf(4) == false) {
        world.edge(4);
    }
    world.fetchAll(one);                                                    // the pause itself is lost, and says so with the next event
    XCTAssertEqual(one.got.size(), static_cast<size_t>(kGPIOEventsKept));
    world.edges.resume(world.edges.nextEnd());
    world.fetchAll(one);
    XCTAssertEqual(one.got.size(), kGPIOEventsKept + 1u);
    XCTAssertEqual(one.got.back().flags, kEventFound | kEventAfterLoss);
    XCTAssertEqual(one.got.back().level, 1);
}

- (void)testWhoSleepsIsWoken
{
    World world;
    Connection one, other;
    world.edges.add(one);
    world.edges.add(other);
    world.edges.watch(one, bit(4), kGPIOEdgesFalling, ++world.now);
    world.edges.watch(other, bit(5), kGPIOEdgesBoth, ++world.now);
    world.edge(5);
    XCTAssertFalse(world.edges.takeNews(), @"nobody sleeps");
    one.sleeping = true;
    world.edge(5);
    world.edge(4);
    XCTAssertFalse(world.edges.takeNews(), @"nothing that it wants");
    world.edge(4);
    XCTAssertTrue(world.edges.takeNews());
}

@end
