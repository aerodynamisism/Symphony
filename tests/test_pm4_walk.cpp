/* Packet framing on the guest's own captured DCB bytes.
 *
 * The dump is /tmp/dcb_oo2/00674-dcb[0].bin, dwords 621..634.  The word at
 * 621 is 0xC0012D00, which looks like a DRAW_INDEX_AUTO header, but its first
 * payload word 0xC0017900 is a SET_UCONFIG_REG header, its second payload word
 * 0x242 is that packet's register, and the word after the draw is that packet's
 * value 0x4.  The draw word is therefore inline data; the real SET_UCONFIG
 * packet starts at 622 and the SET_CONTEXT_REG packet that follows starts at
 * 625.  This test pins the fixed framing: the DRAW word is skipped, the
 * SET_UCONFIG and SET_CONTEXT packets decode, and context 0x102 = 0xA is not
 * lost.
 *
 * The second half checks that a genuine type-0 register write is still
 * accepted, so the fix does not discard the packet class.
 */
#include "command_processor.hpp"

#include <cstdio>
#include <cstdint>
#include <vector>

using namespace p2gpu;

static int failures = 0;

static void expect(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

int main() {
    /* Captured real stream, relative to the DCB's dword 621. */
    const uint32_t captured[] = {
        0xC0012D00u, /* 0: DRAW_INDEX_AUTO, count 1 -> two payload words */
        0xC0017900u, /* 1: guest payload[0], header-shaped */
        0x00000242u, /* 2: guest payload[1] */
        0x00000004u, /* 3: inline data word, not a type-0 register write */
        0xC0016900u, /* 4: SET_CONTEXT_REG, count 1 -> 0x102, 0xA */
        0x00000102u,
        0x0000000Au,
        0xC0026900u, /* 7: SET_CONTEXT_REG, count 2 -> 0x191, 0, 1 */
        0x00000191u,
        0x00000000u,
        0x00000001u,
        0xC0087600u, /* 11: SET_SH_REG, count 8 -> SH 0x10 and the real T# */
        0x00000010u,
        0x01E61380u,
        0x02500000u,
        0x03FFCFFFu,
        0x94D00FACu,
        0x01FFE000u,
        0x00000000u,
        0x00000000u,
        0x00000000u,
    };
    constexpr size_t words = sizeof captured / sizeof captured[0];

    Pm4Walker walker(captured, words);
    Pm4Packet packet;
    std::vector<Pm4Packet> packets;
    while (walker.next(packet))
        packets.push_back(packet);

    expect(walker.skipped() == 1u, "the header-shaped DRAW word is skipped as data");
    expect(packets.size() == 4u, "four real packets decode from the captured stream");
    if (packets.size() == 4u) {
        expect(packets[0].offset == 1u, "the real packet starts one dword after the DRAW word");
        expect(packets[0].opcode == Pm4Opcode::SET_UCONFIG_REG,
               "the masked packet is SET_UCONFIG_REG");
        expect(packets[0].count == 2u, "SET_UCONFIG has two payload words");
        expect(packets[0].payload[0] == 0x00000242u, "SET_UCONFIG reg 0x242");
        expect(packets[0].payload[1] == 0x00000004u, "SET_UCONFIG value 4");
        for (const auto& p : packets)
            expect(p.opcode != Pm4Opcode::DRAW_INDEX_AUTO, "no DRAW is decoded from this data");

        expect(packets[1].offset == 4u, "SET_CONTEXT_REG starts after the SET_UCONFIG packet");
        expect(packets[1].opcode == Pm4Opcode::SET_CONTEXT_REG, "SET_CONTEXT opcode 0x69");
        expect(packets[1].count == 2u, "SET_CONTEXT has two payload words");
        expect(packets[1].payload[0] == 0x00000102u, "SET_CONTEXT reg 0x102");
        expect(packets[1].payload[1] == 0x0000000Au, "SET_CONTEXT value 0xA is not lost");

        expect(packets[2].offset == 7u, "second SET_CONTEXT starts at dword 7");
        expect(packets[2].opcode == Pm4Opcode::SET_CONTEXT_REG, "second SET_CONTEXT opcode");
        expect(packets[2].payload[0] == 0x00000191u, "second SET_CONTEXT reg 0x191");
        expect(packets[2].payload[2] == 0x00000001u, "second SET_CONTEXT value 1");

        expect(packets[3].offset == 11u, "SET_SH_REG starts at dword 11");
        expect(packets[3].opcode == Pm4Opcode::SET_SH_REG, "SET_SH_REG opcode 0x76");
        expect(packets[3].count == 9u, "SET_SH_REG carries SH 0x10 and eight T# words");
        expect(packets[3].payload[0] == 0x00000010u, "SET_SH_REG writes SH 0x10");
    }

    /* A genuine type-0 register write has a data payload, not a packet header. */
    const uint32_t real_type0[] = {0x00000010u, 1u};
    Pm4Walker type0_walker(real_type0, 3u);
    Pm4Packet type0_packet;
    expect(type0_walker.next(type0_packet), "a genuine type-0 write is a packet");
    expect(type0_packet.type == Pm4Type::TYPE_0, "genuine type-0 keeps its type");
    expect(type0_packet.count == 1u, "genuine type-0 has one payload word");
    expect(type0_packet.payload[0] == 1u, "genuine type-0 payload is data");
    expect(type0_walker.skipped() == 0u, "genuine type-0 is not skipped");

    /* Tutorial stream (pf_ok.log): the inline-data DRAW word is followed by an ACQUIRE_MEM
     * header whose payload starts 0x82C40040, not a small register number.  The walker must
     * still treat the DRAW word as data and decode the ACQUIRE_MEM packet that starts there. */
    const uint32_t acquire_payload[] = {
        0xC0012D00u, /* 0: inline-data word shaped like DRAW_INDEX_AUTO */
        0xC0055800u, /* 1: ACQUIRE_MEM header, count 5 -> six payload words */
        0x82C40040u, /* 2: first payload word (large, not a register number) */
        0x00000001u,
        0x00000002u,
        0x00000003u,
        0x00000004u,
        0x00000005u,
        0xC0016900u, /* 8: real SET_CONTEXT_REG packet after ACQUIRE_MEM */
        0x00000102u,
        0x0000000Au,
    };
    constexpr size_t acquire_words = sizeof acquire_payload / sizeof acquire_payload[0];
    Pm4Walker acquire_walker(acquire_payload, acquire_words);
    std::vector<Pm4Packet> acquire_packets;
    while (acquire_walker.next(packet))
        acquire_packets.push_back(packet);
    expect(acquire_walker.skipped() == 1u, "the DRAW word before ACQUIRE_MEM is skipped as data");
    expect(acquire_packets.size() == 2u, "ACQUIRE_MEM and the following SET_CONTEXT decode");
    if (acquire_packets.size() == 2u) {
        expect(acquire_packets[0].offset == 1u, "ACQUIRE_MEM starts one dword after the DRAW word");
        expect(acquire_packets[0].opcode == Pm4Opcode::ACQUIRE_MEM,
               "the real packet is ACQUIRE_MEM");
        expect(acquire_packets[0].count == 6u, "ACQUIRE_MEM has six payload words");
        expect(acquire_packets[0].payload[0] == 0x82C40040u,
               "ACQUIRE_MEM keeps its large first payload word");
        expect(acquire_packets[1].offset == 8u, "SET_CONTEXT follows ACQUIRE_MEM");
        expect(acquire_packets[1].payload[1] == 0xAu, "the packet after ACQUIRE_MEM is not lost");
    }

    /* Colour-target extent hint from the CB_COLOR0_CMASK write (the guest's stream follows
     * CB_COLOR0_BASE immediately with another packet, so the NOP+extent comes after the cmask
     * values 0x31F..0x322).  The next dword after 0xC0001000 is width low16 / height high16. */
    {
        const uint32_t cmask_words[] = {
            0xC0046900u, 0x0000031Fu, 0x00000000u, 0, 0, 0, /* cmask packet: 4 values */
            0xC0001000u, 0x043804BFu,                         /* NOP hint: 1215x1080 */
            0xC0055800u, 0x82C40040u,
        };
        const uint32_t cmask_regs[] = {0x00000000u, 0, 0, 0};
        CbExtentHint hint;
        expect(parseCbExtentHint(0x31Fu, 4u, cmask_regs, cmask_words,
                                 sizeof cmask_words / sizeof cmask_words[0], 6u, 0x01F75680u,
                                 &hint),
               "the NOP extent after CB_COLOR0_CMASK is decoded");
        expect(hint.base == 0x01F75680u && hint.width == 1215u && hint.height == 1080u,
               "the cmask hint carries the base and the 1215x1080 extent");

        const uint32_t header_words[] = {0xC0001000u, 0xC0055800u};
        expect(!parseCbExtentHint(0x31Fu, 4u, cmask_regs, header_words, 2u, 0u, 0x01F75680u,
                                  &hint),
               "a bare NOP followed by an ACQUIRE_MEM header is not an extent");
    }

    if (failures) {
        printf("FAILED: pm4_walk (%d failure(s))\n", failures);
        return 1;
    }
    printf("PASS: pm4_walk\n");
    return 0;
}
