// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750SwapLayerTelemetry.h"
#include <atomic>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <thread>

using namespace swaplayer;

static constexpr uint32_t code(const char (&s)[5])
{
    return uint32_t(s[0]) << 24 | uint32_t(s[1]) << 16 | uint32_t(s[2]) << 8 | uint32_t(s[3]);
}

static Layer yuv(uint32_t id, uint32_t fourcc, uint64_t stride)
{
    return {3840, 2160, {stride, stride}, {0, stride * 2160}, fourcc, 2, uint64_t(id) + 1};
}

static void masksAndMetadata()
{
    Telemetry telemetry;
    Summary s{};
    assert(telemetry.read(s) && s.selected == 0 && s.layers[0].seen == 0);
    telemetry.submit();
    telemetry.submit();
    telemetry.accept();

    Layer first[kLayers] = {yuv(0, code("420v"), 4096), yuv(0, code("x420"), 8192)};
    telemetry.select(0, 40, 3, first);
    assert(telemetry.read(s));
    assert(s.submits == 2 && s.accepted == 1 && s.selected == 1);
    assert(s.last.id == 0 && s.last.ticks == 40 && s.last.changed == 3 && s.last.supplied == 3 && s.last.active == 3);
    assert(s.two == 1 && s.multi == 0);
    assert(s.layers[0].seen == 1 && s.layers[0].fourcc == code("420v"));
    assert(s.layers[1].fourcc == code("x420") && s.layers[1].planes == 2);

    Layer second[kLayers] = {};
    second[1] = yuv(1, code("x420"), 8320);
    telemetry.select(1, 45, 2, second);
    assert(telemetry.read(s));
    assert(s.last.changed == 2 && s.last.supplied == 2 && s.last.active == 3);
    assert(s.layers[0].seen == 1 && s.layers[1].seen == 2);
    assert(s.layers[1].stride[1] == 8320 && s.layers[1].offset[1] == 17971200);

    Layer nulls[kLayers] = {};
    telemetry.select(2, 50, 2, nulls);
    assert(telemetry.read(s));
    assert(s.last.changed == 2 && s.last.supplied == 0 && s.last.active == 1);
    assert(s.changed[2] == 2 && s.supplied[0] == 1 && s.supplied[2] == 1);
    assert(s.layers[1].seen == 2); // Hide clears active, while the retained metadata still identifies the last surface.

    telemetry.select(3, 51, 0, nulls);
    assert(telemetry.read(s));
    assert(s.last.changed == 0 && s.last.supplied == 0 && s.last.active == 1);
    assert(s.changed[0] == 1 && s.supplied[0] == 2);

    constexpr uint32_t lastId = UINT32_MAX;
    Layer last[kLayers] = {yuv(lastId, code("420v"), 4096), yuv(lastId, code("x420"), 8192),
                           yuv(lastId, code("x420"), 8192), yuv(lastId, code("BGRA"), 16384)};
    telemetry.select(lastId, UINT64_MAX, 0xf, last);
    assert(telemetry.read(s));
    assert(s.last.active == 0xf && s.multi == 1 && s.layers[3].seen == uint64_t(lastId) + 1);

    char text[kTextBytes];
    assert(format(s, text, sizeof(text)));
    assert(strstr(text, "submits=2 accepted=1 selected=5 two=1 multi=1"));
    assert(strstr(text, "last=4294967295 ticks=18446744073709551615 changed=f supplied=f active=f"));
    assert(strstr(text, "bins(changed/supplied)=1/2,0/0,2/1,1/1,"));
    assert(strstr(text, "L0@4294967295=34323076/3840x2160 planes=2 stride=4096,4096 offset=0,8847360"));
    assert(strstr(text, "L1@4294967295=78343230/3840x2160 planes=2 stride=8192,8192"));
}

static void stickyVideoEvidence()
{
    Telemetry telemetry;
    Summary s{};
    const gopcompose::BaseGeometry sourceGeometry{{-8, 16, 3840, 2160}, {32, -4, 1920, 1080}};
    const gopcompose::BaseGeometry rgbGeometry{{0, 0, 1920, 1080}, {0, 0, 3200, 2136}};
    Layer rgb[kLayers] = {{1920, 1080, {7680, 0}, {}, code("BGRA"), 0, 1},
                          {64, 64, {256, 0}, {}, code("BGRA"), 0, 1}};
    telemetry.select(0, 10, 3, rgb, rgbGeometry);
    assert(telemetry.read(s));
    assert(s.yuv_swaps == 0 && s.multi_layer_rgb_swaps == 1 && s.multi_layer_yuv_swaps == 0);

    uint32_t id = 0;
    for (const auto fourcc : {code("x420"), code("420v")}) {
        const uint32_t evidenceId = ++id;
        Layer video[kLayers] = {rgb[0], {}, yuv(evidenceId, fourcc, 8192)};
        video[0].seen = uint64_t(evidenceId) + 1;
        video[2].planes = 1; // Force classification by fourcc alone.
        video[2].stride[1] = video[2].offset[1] = 0;
        telemetry.select(evidenceId, 10 * evidenceId, 0xd, video, sourceGeometry);
        for (unsigned frame = 0; frame < 8; ++frame) {
            rgb[0].seen = uint64_t(++id) + 1;
            telemetry.select(id, 10 * id, 5, rgb, rgbGeometry);
        }
        assert(telemetry.read(s));
        const unsigned evidenceCount = fourcc == code("x420") ? 1 : 2;
        assert(s.yuv_swaps == evidenceCount && s.multi_layer_yuv_swaps == evidenceCount && s.multi_layer_rgb_swaps == 1);
        assert(s.last.id == id && s.last.supplied == 1 && s.layers[0].fourcc == code("BGRA"));
        assert(s.base.source == rgbGeometry.source && s.base.destination == rgbGeometry.destination);
        const auto &last = s.last_yuv;
        assert(last.swap.id == evidenceId && last.swap.changed == 0xd && last.swap.supplied == 5);
        assert(last.layers[0].fourcc == code("BGRA") && last.layers[0].seen == video[0].seen);
        assert(last.layers[0].width == 1920 && last.layers[0].height == 1080 && last.layers[0].stride[0] == 7680);
        assert(last.layers[1].seen == 0 && last.layers[3].seen == 0);
        assert(last.layers[2].fourcc == fourcc && last.layers[2].seen == video[2].seen);
        assert(last.layers[2].width == 3840 && last.layers[2].height == 2160);
        assert(last.layers[2].planes == 1 && last.layers[2].stride[0] == 8192 && last.layers[2].stride[1] == 0);
        assert(last.base.source == sourceGeometry.source && last.base.destination == sourceGeometry.destination);
    }

    char text[kTextBytes];
    assert(format(s, text, sizeof(text)));
    assert(strstr(text, "yuv_swaps=2 multi_layer_rgb_swaps=1 multi_layer_yuv_swaps=2"));
    const char *sticky = strstr(text, "last_yuv={id=10 changed=d supplied=5");
    assert(sticky && strstr(sticky, "src=-8,16,3840,2160 dst=32,-4,1920,1080"));
    assert(strstr(sticky, "L2@10=34323076/3840x2160 planes=1 stride=8192,0"));

    Layer multiplane[kLayers]{};
    multiplane[2] = yuv(++id, code("b3a8"), 8192); // RGB fourcc with two planes qualifies by layout.
    telemetry.select(id, 10 * id, 4, multiplane, sourceGeometry);
    assert(telemetry.read(s) && s.yuv_swaps == 3 && s.last_yuv.swap.id == id);
    assert(s.last_yuv.swap.supplied == 4 && s.last_yuv.layers[0].seen == 0);
    assert(s.last_yuv.base.source.empty() && s.last_yuv.base.destination.empty());
    assert(format(s, text, sizeof(text)));
    sticky = strstr(text, "last_yuv={");
    assert(sticky && !strstr(sticky, "src=") && !strstr(sticky, "dst="));
}

static void allBinsAndBounds()
{
    Telemetry telemetry;
    Layer layers[kLayers]{};
    for (auto &l : layers) l.seen = 1;
    for (unsigned mask = 0; mask < kBins; ++mask) telemetry.select(0, mask, mask | 0x100, layers);
    Summary s{};
    assert(telemetry.read(s));
    assert(s.selected == kBins && s.two == 6 && s.multi == 5);
    assert(s.last.changed == kBins - 1 && s.last.supplied == kBins - 1);
    for (unsigned i = 0; i < kBins; ++i) {
        assert(s.changed[i] == 1 && s.supplied[i] == 1);
        s.changed[i] = s.supplied[i] = UINT64_MAX;
    }
    s.submits = s.accepted = s.selected = s.two = s.multi = UINT64_MAX;
    s.yuv_swaps = s.multi_layer_rgb_swaps = s.multi_layer_yuv_swaps = UINT64_MAX;
    s.last.id = UINT32_MAX;
    s.last.ticks = UINT64_MAX;
    for (auto &l : s.layers) {
        l.width = l.height = l.stride[0] = l.stride[1] = l.offset[0] = l.offset[1] = UINT64_MAX;
        l.fourcc = l.planes = UINT32_MAX;
        l.seen = uint64_t(UINT32_MAX) + 1;
    }
    const gopcompose::Rect extreme{INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
    s.base = {extreme, extreme};
    s.last_yuv.swap = s.last;
    s.last_yuv.base = s.base;
    for (unsigned i = 0; i < kLayers; ++i) s.last_yuv.layers[i] = s.layers[i];
    char text[kTextBytes];
    assert(format(s, text, sizeof(text)));
    assert(strstr(text, "18446744073709551615x18446744073709551615 planes=4294967295"));
    const char *sticky = strstr(text, "last_yuv={id=4294967295");
    assert(sticky && strstr(sticky, "dst=-2147483648,-2147483648,-2147483648,-2147483648"));
    assert(strstr(sticky, "L3@4294967295=ffffffff"));
    assert(!strstr(text, "0x") && !strstr(text, "(nil)"));
    assert(strlen(text) < sizeof(text) - 1);
    char tiny[] = {'!', '!', '!', '!'};
    assert(!format(s, tiny + 1, 2));
    assert(tiny[0] == '!' && tiny[2] == '\0' && tiny[3] == '!');
    assert(!format(s, nullptr, 0));
}

static void concurrentRead()
{
    Telemetry telemetry;
    std::atomic<bool> finished = false;
    const auto check = [](const Summary &s) {
        assert(s.submits >= s.accepted && s.changed[1] == s.supplied[1]);
        assert(s.changed[1] == s.selected && s.yuv_swaps == s.selected);
        if (s.selected) {
            assert(s.last.id == s.selected && s.last.ticks == s.selected * 10);
            assert(s.last.active == 1 && s.layers[0].seen == s.selected + 1);
            assert(s.last_yuv.swap.id == s.last.id && s.last_yuv.layers[0].seen == s.layers[0].seen);
        }
    };
    std::thread writer([&] {
        for (uint32_t i = 1; i <= 20000; ++i) {
            telemetry.submit();
            Layer base[kLayers] = {yuv(i, code("420v"), 4096)};
            telemetry.select(i, 10u * i, 1, base);
            telemetry.accept();
        }
        finished = true;
    });
    do {
        Summary s{};
        if (telemetry.read(s)) check(s);
    } while (!finished.load());
    writer.join();
    Summary s{};
    assert(telemetry.read(s));
    check(s);
    assert(s.submits == 20000 && s.selected == 20000 && s.accepted == 20000);
}

int main()
{
    masksAndMetadata();
    stickyVideoEvidence();
    allBinsAndBounds();
    concurrentRead();
}
