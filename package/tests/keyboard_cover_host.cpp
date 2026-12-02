// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../KeyboardCover.cpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
unsigned checks;
#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::exit(1); \
    } \
    ++checks; \
} while (false)

struct Element {
    unsigned operation, report, page, usage, size, count, logicalMax, physicalMax, unit, exponent;
};

void checkDescriptor(const IOMemoryDescriptor &descriptor)
{
    unsigned g[16] = {};
    unsigned usage = 0;
    unsigned bits[16][256] = {};
    std::vector<Element> elements;
    std::vector<std::array<unsigned, 3>> collections;

    for (size_t i = 0; i < descriptor.length;) {
        const uint8_t tag = descriptor.data[i++];
        const unsigned size = (tag & 3) == 3 ? 4 : tag & 3;
        const unsigned type = (tag >> 2) & 3, key = tag >> 4;
        CHECK(size <= descriptor.length - i);
        uint32_t value = 0;
        for (unsigned j = 0; j < size; ++j)
            value |= uint32_t(descriptor.data[i++]) << (8 * j);
        if (type == 1) {
            g[key] = value;
        } else if (type == 2 && key == 0) {
            usage = value;
        } else if (type == 0) {
            if (key == 10)
                collections.push_back({g[0], usage, value});
            if (key == 8 || key == 9 || key == 11) {
                CHECK(g[8] > 0 && g[8] < 256);
                bits[key][g[8]] += g[7] * g[9];
                if (!(value & 1))
                    elements.push_back({key, g[8], g[0], usage, g[7], g[9],
                        g[2], g[4], g[6], g[5]});
            }
            usage = 0;
        }
    }

    auto countCollection = [&](unsigned page, unsigned id, unsigned kind) {
        return std::count(collections.begin(), collections.end(), std::array<unsigned, 3>{page, id, kind});
    };
    CHECK(countCollection(1, 6, 1) == 1);
    CHECK(countCollection(0x0d, 5, 1) == 1);
    CHECK(countCollection(0x0d, 0x22, 0) == WN8030_TOUCHPAD_FINGERS);
    CHECK(countCollection(0xff00, 0x0f, 1) == 1);
    CHECK(bits[8][WN8030_KEYBOARD_ID] == (WN8030_KEYBOARD_REPORT - 1) * 8);
    CHECK(bits[8][WN8030_CONSUMER_ID] == (WN8030_CONSUMER_REPORT - 1) * 8);
    CHECK(bits[8][WN8030_TOUCHPAD_ID] == (WN8030_TOUCHPAD_REPORT - 1) * 8);
    CHECK(bits[11][kBacklightId] == (kBacklightReportSize - 1) * 8);
    CHECK(bits[8][kPowerId] == 8 && bits[11][kPowerId] == 8);
    CHECK(bits[9][kMicMuteId] == 8 && bits[11][kSurfaceSwitchId] == 8);

    unsigned validAxes = 0, power = 0, backlightUsages = 0, surface = 0;
    for (const auto &element : elements) {
        if (element.report == WN8030_TOUCHPAD_ID && element.page == 1) {
            CHECK(element.unit == 0x11 && element.exponent == 0x0f);
            CHECK(element.size == 16 && element.count == 1);
            if (element.usage == 0x30)
                CHECK(element.logicalMax == WN8030_TOUCHPAD_X_MAX && element.physicalMax == WN8030_TOUCHPAD_X_MM);
            else {
                CHECK(element.usage == 0x31);
                CHECK(element.logicalMax == WN8030_TOUCHPAD_Y_MAX && element.physicalMax == WN8030_TOUCHPAD_Y_MM);
            }
            ++validAxes;
        }
        if (element.report == kPowerId && element.page == 7 && element.usage == 0x66)
            ++power;
        if (element.report == kBacklightId && element.page == 0xff70) {
            CHECK(element.operation == 11 && element.size == 16);
            CHECK(element.usage == 1 || element.usage == 2);
            backlightUsages |= 1u << element.usage;
        }
        if (element.report == kSurfaceSwitchId && element.page == 0x0d && element.usage == 0x57)
            ++surface;
    }
    CHECK(validAxes == WN8030_TOUCHPAD_FINGERS * 2);
    CHECK(power == 2 && backlightUsages == 6 && surface == 1);
}

struct Value {
    unsigned calls;
    uint8_t last;
};
void save(void *ctx, uint8_t value)
{
    auto &sink = *static_cast<Value *>(ctx);
    ++sink.calls;
    sink.last = value;
}

void checkReports(ShengKeyboardCover &cover)
{
    Value caps{}, mic{}, brightness{};
    sheng_keyboard_cover_output_sink(save, &caps);
    sheng_keyboard_cover_mic_mute_sink(save, &mic);
    sheng_keyboard_cover_backlight_sink(save, &brightness);

    IOMemoryDescriptor buffer;
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        buffer.data = bytes;
        buffer.length = bytes.size();
    };

    sheng_keyboard_cover_backlight_level(&cover, 42);
    put({0, 0, 0, 0, 0});
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnSuccess);
    CHECK(buffer.data == (std::vector<uint8_t>{kBacklightId, 42, 0, 0, 0}));
    CHECK(brightness.calls == 0);
    auto *oversize = IOBufferMemoryDescriptor::withCapacity(WN8030_TOUCHPAD_REPORT, kIODirectionNone);
    CHECK(cover.getReport(oversize, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnSuccess);
    CHECK(oversize->getLength() == kBacklightReportSize);
    oversize->release();

    put({kBacklightId, 75, 0, 250, 0});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, 0) == kIOReturnSuccess);
    CHECK(brightness.calls == 1 && brightness.last == 75);
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnSuccess);
    CHECK(brightness.calls == 1);
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kPowerId) == kIOReturnBadArgument);

    put({75, 0, 100, 0});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnSuccess);
    CHECK(brightness.calls == 1);
    put({kBacklightId, 101, 0, 0, 0});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnBadArgument);
    put({kBacklightId, 20, 1, 0, 0});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnBadArgument);
    put({kBacklightId, 50});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnBadArgument);
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnNoSpace);
    put({0, 0, 0, 0, 0});
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeFeature, kBacklightId) == kIOReturnSuccess);
    CHECK(buffer.data == (std::vector<uint8_t>{kBacklightId, 75, 0, 100, 0}));
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeOutput, kBacklightId) == kIOReturnUnsupported);

    put({WN8030_KEYBOARD_ID, 2});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeOutput, WN8030_KEYBOARD_ID) == kIOReturnSuccess);
    CHECK(caps.calls == 1 && caps.last == 1);
    put({1});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeOutput, WN8030_KEYBOARD_ID) == kIOReturnSuccess);
    CHECK(caps.calls == 2 && caps.last == 0);
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeOutput, kMicMuteId) == kIOReturnSuccess);
    CHECK(mic.calls == 1 && mic.last == 1);

    const uint8_t touch[WN8030_TOUCHPAD_REPORT] = {WN8030_TOUCHPAD_ID, 1, 7, 9, 10};
    put({kSurfaceSwitchId, 0});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kSurfaceSwitchId) == kIOReturnSuccess);
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeFeature, kSurfaceSwitchId) == kIOReturnSuccess);
    CHECK(buffer.data == (std::vector<uint8_t>{kSurfaceSwitchId, 0}));
    cover.submit(touch, sizeof touch);
    CHECK(reports.back()[1] == 1 && reports.back()[2] == 0 && reports.back()[3] == 9);
    put({1});
    CHECK(cover.setReport(&buffer, kIOHIDReportTypeFeature, kSurfaceSwitchId) == kIOReturnSuccess);
    cover.submit(touch, sizeof touch);
    CHECK(reports.back()[1] == 1 && reports.back()[2] == 7 && reports.back()[3] == 9);
    const uint8_t malformed[] = {WN8030_TOUCHPAD_ID, 1};
    cover.submit(malformed, sizeof malformed);
    CHECK(reports.size() == 2);
    cover.setEnabled(false);
    CHECK(reports.back() == (std::vector<uint8_t>{kPowerId, 0}));
    put({0, 0});
    CHECK(cover.getReport(&buffer, kIOHIDReportTypeFeature, kPowerId) == kIOReturnSuccess);
    CHECK(buffer.data == (std::vector<uint8_t>{kPowerId, 0}));
}

void checkSerialization(ShengKeyboardCover &cover, IOService &provider)
{
    reports.clear();
    descriptors.clear();
    const unsigned allocated = allocations;
    const uint8_t key[] = {WN8030_KEYBOARD_ID, 2, 0, 4, 0, 0, 0, 0, 0};
    const uint8_t consumer[] = {WN8030_CONSUMER_ID, 0xe9, 0};
    reportCallback = [&] {cover.submit(consumer, sizeof consumer);};
    cover.submit(key, sizeof key);
    reportCallback = nullptr;
    CHECK(reports.size() == 1 && reports[0] == std::vector<uint8_t>(key, key + sizeof key));

    std::thread first([&] {
        for (unsigned i = 0; i < 500; ++i)
            cover.submit(key, sizeof key);
    });
    std::thread second([&] {
        for (unsigned i = 0; i < 500; ++i)
            cover.submit(consumer, sizeof consumer);
    });
    first.join();
    second.join();
    CHECK(reports.size() == 1001 && allocations == allocated);
    for (unsigned i = 0; i < reports.size(); ++i) {
        CHECK(descriptors[i] == descriptors[0]);
        CHECK(reports[i] == (reports[i][0] == WN8030_KEYBOARD_ID ?
            std::vector<uint8_t>(key, key + sizeof key) : std::vector<uint8_t>(consumer, consumer + sizeof consumer)));
    }
    cover.stop(&provider);
    cover.submit(key, sizeof key);
    CHECK(reports.size() == 1001);
}
}

int main()
{
    IOService provider;
    const unsigned baseline = liveObjects;
    for (unsigned failure = 0; failure < 3; ++failure) {
        failCapacity = failure == 0;
        failGateAdd = failure == 1;
        failSuperStart = failure == 2;
        auto cover = new ShengKeyboardCover;
        CHECK(!cover->start(&provider));
        cover->release();
        CHECK(liveObjects == baseline);
    }
    failCapacity = failGateAdd = failSuperStart = false;
    auto cover = new ShengKeyboardCover;
    CHECK(cover->start(&provider));
    auto *vendor = cover->newVendorIDNumber();
    auto *product = cover->newProductIDNumber();
    CHECK(vendor->value == 0x05ac && product->value == 0x0450);
    vendor->release();
    product->release();
    IOMemoryDescriptor *descriptor = nullptr;
    CHECK(cover->newReportDescriptor(&descriptor) == kIOReturnSuccess);
    checkDescriptor(*descriptor);
    descriptor->release();
    checkReports(*cover);
    checkSerialization(*cover, provider);
    cover->release();
    auto *sensor = OSDynamicCast(ShengKeyboardCover, uke_cover_sensor_allocate());
    CHECK(sensor && sensor->start(&provider));
    CHECK(sensor->newReportDescriptor(&descriptor) == kIOReturnSuccess);
    CHECK(descriptor->data == std::vector<uint8_t>(kLidDescriptor, kLidDescriptor + sizeof kLidDescriptor));
    descriptor->release();
    CHECK(uke_cover_sensor_publish(sensor, true));
    CHECK(reports.back() == (std::vector<uint8_t>{kLidReportId, 1}));
    {
        IOMemoryDescriptor lid;
        lid.data.resize(2);
        lid.length = 2;
        CHECK(sensor->getReport(&lid, kIOHIDReportTypeInput, kLidReportId) == kIOReturnSuccess);
        CHECK(lid.data == reports.back());
    }
    CHECK(uke_cover_sensor_publish(sensor, false));
    CHECK(reports.back() == (std::vector<uint8_t>{kLidReportId, 0}));
    sensor->release();
    CHECK(liveObjects == baseline);
    std::printf("PASS keyboard HID: %u checks\n", checks);
}
