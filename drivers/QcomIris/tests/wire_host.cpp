// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>

#include "VtWire.h"

int main()
{
    using namespace vtwire;
    Plist props;
    const int keys[] = {props.string("ForceKeyFrame")};
    const int values[] = {props.boolean(true)};
    uint8_t data[256];
    const auto size = props.write(props.dict(keys, values, 1), data, sizeof data);
    assert(size && plistDictionaryTrue(data, size, "ForceKeyFrame"));
    for (uint32_t count = 0; count < size; ++count)
        assert(!plistDictionaryTrue(data, count, "ForceKeyFrame"));
    assert(!plistDictionaryTrue(data, size, "ExpectedFrameRate"));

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
    puts("wire: 24A446 encoder property and ForceKeyFrame plist bounds passed");
}
