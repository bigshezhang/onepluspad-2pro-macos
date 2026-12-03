// SPDX-License-Identifier: GPL-2.0-only
#include "SmartSens.h"
#include "CameraPreview.h"
#include "CameraLease.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
using namespace erhaicamera;
// Board fixtures: sm8750-erhai.dts, erhai-v0.12.2. Production consumes DT properties.
constexpr BoardSensor rear{0x36,1,24000000,4,600000000,4,115,116,0,0x88c};
constexpr BoardSensor front{0x10,4,24000000,5,368000000,4,4,5,7,0};
struct Model {
    Sensor sensor;
    std::vector<std::string> events;
    std::map<unsigned, unsigned> regs;
    unsigned operations=0, failAt=0, elapsed=0, resetAt=0;
    bool released=false, clock=false, rails[8]={};
    bool op() { return ++operations != failAt; }
    bool vote(Rail r, bool on) {
        assert(!shared(r) || on);
        events.push_back(std::string(on ? "+" : "-")+std::to_string(unsigned(r)));
        rails[unsigned(r)]=on;
        return op();
    }
    bool reset(const BoardSensor &b, bool high) {
        assert(sensor==Sensor::rear ? b.resetPpid==0x88c : b.reset==7 && b.resetPpid==0);
        assert(!high || clock);
        released=high; resetAt=elapsed; events.push_back(high ? "release" : "assert"); return op();
    }
    bool mclk(unsigned n, unsigned hz, bool on) {
        assert(n==(sensor==Sensor::rear ? 1u : 4u) && hz==24000000);
        clock=on; events.push_back(on ? "clock+" : "clock-"); return op();
    }
    void delay(unsigned us) { elapsed+=us; }
    bool read(unsigned address, unsigned reg, unsigned bytes, uint32_t &value) {
        assert(address==(sensor==Sensor::rear ? 0x36u : 0x10u));
        assert(reg==0x3107 && bytes==2 && released && clock && elapsed-resetAt>=12000);
        assert(rails[0] && rails[sensor==Sensor::rear ? 1 : 2] && rails[3]);
        value=chipId(sensor); events.push_back("id"); return op();
    }
    bool write(unsigned address, unsigned reg, unsigned bytes, unsigned value) {
        assert(address==(sensor==Sensor::rear ? 0x36u : 0x10u));
        assert(clock && released);
        if (!op()) return false;
        for (unsigned i=0;i<bytes;++i) regs[reg+i]=(value >> ((bytes-1-i)*8))&255;
        return true;
    }
};
void sensorTests(Sensor sensor, const BoardSensor &board) {
    Model m{sensor, {}, {}}; SmartSens<Model> s(m, board, sensor);
    assert(s.powerOn());
    assert(!s.start());
    const std::vector<std::string> start={sensor==Sensor::rear ? "+5" : "+6","+7","assert","+0",sensor==Sensor::rear ? "+1" : "+2","+3","clock+","release","id"};
    assert(m.events==start);
    for (bool bin : {false,true}) {
        assert(s.configure(bin)); auto expected=mode(sensor,bin);
        assert(((m.regs[0x3208]<<8)|m.regs[0x3209])==expected.width);
        assert(((m.regs[0x320a]<<8)|m.regs[0x320b])==expected.height);
        assert(((m.regs[0x320e]<<8)|m.regs[0x320f])==expected.vts);
    }
    assert(s.controls(1000,16384)); assert(m.regs[sensor==Sensor::rear ? 0x3e09 : 0x3e08]==15 && m.regs[0x3e07]==128);
    assert(((m.regs[0x3e00]<<16)|(m.regs[0x3e01]<<8)|m.regs[0x3e02])==32000);
    assert(s.start() && m.regs[0x0100]==1);
    for (auto rail : {Rail::phyRear,Rail::phyFront,Rail::phyPll}) {
        assert(s.vote(rail,true)); auto before=m.operations;
        assert(s.vote(rail,false) && m.operations==before && m.rails[unsigned(rail)]);
    }
    assert(s.powerOff());
    assert(m.regs[0x0100]==0 && !m.clock && !m.released);
    assert(m.events[m.events.size()-3]=="-3");
    assert(m.events[m.events.size()-2]==(sensor==Sensor::rear ? "-1" : "-2"));
    assert(m.events.back()=="-0");
    for (unsigned fault=1;fault<=9;++fault) {
        Model broken{sensor, {}, {}}; broken.failAt=fault;
        SmartSens<Model> attempt(broken,board,sensor);
        assert(!attempt.powerOn());
        assert(!broken.clock && !broken.released);
        for (unsigned i=0;i<5;++i) assert(!broken.rails[i]);
    }
}
void ispTests() {
    constexpr unsigned w=8,h=4,stride=10;
    uint8_t raw[h*stride]={},rgb[24],bgra[32]; float work[24]; PianoIspStats st{};
    for (unsigned phase=0;phase<4;++phase) {
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
            unsigned channel=pianoBayerChannel(phase,y%2,x%2);
            unsigned value=64+(x<4 ? 80 : 160)*(channel==1 ? 2 : 1);
            auto *g=raw+y*stride+x/4*5;
            g[x%4]=value>>2; g[4]=uint8_t((g[4]&~(3u<<(2*(x%4))))|((value&3)<<(2*(x%4))));
        }
        assert(!erhaiPreview(raw,w,h,stride,phase,64,1,work,rgb,bgra,&st));
        assert(st.width==4 && st.height==2);
        for (unsigned i=0;i<8;++i) {
            assert(bgra[4*i+3]==255 && bgra[4*i]>0);
            assert(bgra[4*i]==bgra[4*i+1] && bgra[4*i+1]==bgra[4*i+2]);
            assert(bgra[4*i]==rgb[(7-i)*3+2]);
        }
        assert(bgra[0]>bgra[12]);
    }
}
// The sensors' colour filter is BGGR (CameraLease.h). A red patch and a blue patch read through
// that filter must stay red and blue under the order the kext reports, and swap under RGGB.
static void colourTests() {
    constexpr unsigned w=16,h=4,stride=20;
    static_assert(pianocamera::kSensorBayer==kPianoCameraBGGR);
    uint8_t raw[h*stride]={},rgb[8*2*3],bgra[8*2*4]; float work[8*2*3]; PianoIspStats st{};
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const unsigned channel=pianoBayerChannel(kPianoCameraBGGR,y%2,x%2);   // the physical filter
        static const unsigned red[3]={600,150,120}, blue[3]={120,170,600};
        const unsigned value=64+(x<8 ? red : blue)[channel];
        auto *g=raw+y*stride+x/4*5;
        g[x%4]=value>>2; g[4]=uint8_t((g[4]&~(3u<<(2*(x%4))))|((value&3)<<(2*(x%4))));
    }
    assert(!erhaiPreview(raw,w,h,stride,pianocamera::kSensorBayer,64,1,work,rgb,bgra,&st));
    assert(rgb[0]>rgb[2]+40 && rgb[7*3+2]>rgb[7*3]+40);           // left red, right blue (before the rotation)
    assert(bgra[2]<bgra[0] && bgra[7*4+2]>bgra[7*4]);             // rotated 180 degrees into BGRA: blue first, red last
    assert(!erhaiPreview(raw,w,h,stride,kPianoCameraRGGB,64,1,work,rgb,bgra,&st));
    assert(rgb[0]<rgb[2] && rgb[7*3+2]<rgb[7*3]);                 // the old report swaps them
}
int main() {
    assert(phyTimerRcg(4)==0x10084 && phyTimerBranch(4)==0x1009c && phyBranch(4)==0x100a0);
    assert(phyTimerRcg(5)==0x100a4 && phyTimerBranch(5)==0x100bc && phyBranch(5)==0x100c0);
    assert(bayer(false,false)==0 && bayer(true,false)==1 && bayer(false,true)==2 && bayer(true,true)==3);
    sensorTests(Sensor::rear,rear); sensorTests(Sensor::front,front); ispTests(); colourTests();
    puts("camera_sensor_host: sensor sequencing, failure cleanup, shared rails, tables, controls, ISP and colour order passed");
}
