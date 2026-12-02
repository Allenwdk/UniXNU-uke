// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>

#include "VtWire.h"

static void hevcConfiguration()
{
    using namespace vtwire;
    uint8_t atom[4096] = {};
    put32(atom + 4, cc("hvcC"));
    uint8_t *record = atom + 8;
    record[0] = 1;
    record[17] = 2;
    record[21] = 0x0f;
    record[22] = 4;
    uint8_t *cursor = record + 23;
    const unsigned lengths[] = {24, 48, 6, 2317};
    const uint8_t types[] = {32, 33, 34, 39};
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned length = lengths[i];
        *cursor++ = 0x80 | types[i];
        *cursor++ = 0;
        *cursor++ = 1;
        *cursor++ = length >> 8;
        *cursor++ = length;
        memset(cursor, types[i], length);
        cursor += length;
    }
    const uint32_t size = uint32_t(cursor - atom);
    put32(atom, size);
    ImageDescription description = {cc("hvc1"), 1920, 1080, atom, size};
    DecoderConfiguration configuration;
    uint8_t prefix[4096];
    assert(!decoderConfiguration(description, prefix, 512, configuration));
    assert(decoderConfiguration(description, prefix, sizeof prefix, configuration));
    assert(configuration.nalLength == 4 && configuration.temporalLayers == 1 && configuration.tenBit);
    unsigned offset = 0;
    for (unsigned i = 0; i < 4; ++i) {
        assert(be32(prefix + offset) == 1 && prefix[offset + 4] == types[i]);
        offset += 4 + lengths[i];
    }
    assert(offset == configuration.size);
    description.extensionsSize--;
    assert(!decoderConfiguration(description, prefix, sizeof prefix, configuration));
}

int main()
{
    using namespace vtwire;
    const bool requests[] = {false, true};
    for (const bool force : requests) {
        Plist props;
        const int keys[] = {props.string("EncoderForceKeyframe")};
        const int values[] = {props.boolean(force)};
        uint8_t message[256];
        const uint8_t uuid[16] = {};
        Writer w(message, sizeof message);
        w.header(cc("efrm"), FlagRequest, uuid, 1);
        w.plist(cc(",fpr"), props, props.dict(keys, values, 1));
        assert(w.ok() && encoderForceKeyframe(message, w.size()) == force);
        assert(!encoderForceKeyframe(message, w.size() - 1));
    }
    uint8_t data[256];

    Plist rate;
    const auto rateSize = rate.write(rate.integer(30), data, sizeof data);
    uint32_t rateQ16 = 0;
    assert(rateSize && plistUnsigned(data, rateSize, 16, rateQ16) && rateQ16 == (30u << 16));
    data[rateSize - 1] = 0xff;
    assert(!plistUnsigned(data, rateSize, 16, rateQ16));

    Plist key;
    const auto keySize = key.write(key.string("MaxKeyFrameInterval"), data, sizeof data);
    char name[32];
    assert(keySize && plistString(data, keySize, name, sizeof name) && !strcmp(name, "MaxKeyFrameInterval"));
    data[9] = 0x1f;
    assert(!plistString(data, keySize, name, sizeof name));
    hevcConfiguration();
    puts("wire: 24A446 encoder properties and HEVC configuration with SEI passed");
}
