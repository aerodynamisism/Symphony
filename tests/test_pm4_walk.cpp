/* Packet framing on the guest's own captured DCB bytes.
 *
 * Root cause pinned by this test (pass pi): a type-3 packet is header + count + 2
 * dwords for every opcode, NOP included.  The guest uses NOP packets with a non-zero
 * count as inline-data containers (the CP skips the whole body; e.g. its shader
 * constant block 0xC0401000 NOP count 0x40, and the 12-dword NOP tail of a shader
 * bind).  Treating a NOP as one dword made the walk parse body words as packets and
 * swallow the real SET_SH_REG binds behind them, which made present frames white,
 * black or garbled.  A zero-count NOP still has one body dword (the extent hint or
 * the last word of the bind slot).
 *
 * The test also checks that a genuine type-0 register write is still accepted and
 * that the CB_COLOR0_CMASK trailing NOP extent hint still decodes.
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
    /* A NOP packet with 11 payload words whose body is packet-shaped stale data
     * (a fake EVENT_WRITE_EOP and the real present SH08 bind inside it); the real
     * binds start after the NOP body. */
    const uint32_t nop_block[] = {
        0xC00A1000u, /* 0: NOP, count 10 -> 11 body dwords, 12 total */
        0xC0044700u, 0xC0027600u, 0x00000008u, 0x01FCFFFEu, 0x00000060u, /* 1..5 */
        0x000C0082u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, /* 6..11 */
        0xC0027600u, 0x00000008u, 0x01FCFFFEu, 0x00000060u, /* 12: real SH08=fe00 */
        0xC0016900u, 0x00000102u, 0x0000000Au,               /* 16: real SET_CONTEXT */
    };
    constexpr size_t nop_words = sizeof nop_block / sizeof nop_block[0];
    Pm4Walker nop_walker(nop_block, nop_words);
    Pm4Packet packet;
    std::vector<Pm4Packet> nop_packets;
    while (nop_walker.next(packet))
        nop_packets.push_back(packet);
    expect(nop_walker.skipped() == 0u, "the NOP body is skipped without stray dwords");
    expect(nop_packets.size() == 3u, "NOP, SH bind and SET_CONTEXT decode");
    if (nop_packets.size() == 3u) {
        expect(nop_packets[0].opcode == Pm4Opcode::NOP && nop_packets[0].offset == 0u &&
                   nop_packets[0].count == 11u,
               "the NOP keeps its 11 body dwords");
        expect(nop_packets[0].payload[0] == 0xC0044700u,
               "the NOP body starts at the first payload word");
        expect(nop_packets[1].opcode == Pm4Opcode::SET_SH_REG &&
                   nop_packets[1].offset == 12u &&
                   nop_packets[1].payload[0] == 0x00000008u &&
                   nop_packets[1].payload[1] == 0x01FCFFFEu,
               "SH08=fe00 after the NOP body is not swallowed");
        expect(nop_packets[2].opcode == Pm4Opcode::SET_CONTEXT_REG &&
                   nop_packets[2].offset == 16u &&
                   nop_packets[2].payload[1] == 0x0000000Au,
               "the SET_CONTEXT packet after SH bind decodes");
    }

    /* A zero-count NOP (0xC0001000) still owns one body dword.  The guest's bind slot
     * puts the trailing word there; it must be skipped with the NOP, not decoded as a
     * fake packet that swallows the SH bind that follows. */
    {
        const uint32_t zero_nop[] = {
            0xC0001000u, /* NOP, count 0 -> one payload word */
            0xC0044700u, /* body word that looks like EVENT_WRITE_EOP */
            0xC0027600u, 0x00000008u, 0x01FCFFFEu, 0x00000060u, /* real SH08=fe00 */
        };
        Pm4Walker zero_walker(zero_nop, sizeof zero_nop / sizeof zero_nop[0]);
        std::vector<Pm4Packet> zero_packets;
        while (zero_walker.next(packet))
            zero_packets.push_back(packet);
        expect(zero_walker.skipped() == 0u, "the zero-count NOP body is not stray");
        expect(zero_packets.size() == 2u, "zero NOP and SH bind decode");
        if (zero_packets.size() == 2u) {
            expect(zero_packets[0].opcode == Pm4Opcode::NOP && zero_packets[0].count == 1u &&
                       zero_packets[0].payload[0] == 0xC0044700u,
                   "the zero-count NOP consumes its one body dword");
            expect(zero_packets[1].opcode == Pm4Opcode::SET_SH_REG &&
                       zero_packets[1].offset == 2u &&
                       zero_packets[1].payload[1] == 0x01FCFFFEu,
                   "the SH bind after the zero-count NOP decodes");
        }
    }

    /* A genuine type-0 register write has a data payload, not a packet header. */
    {
        const uint32_t real_type0[] = {0x00000010u, 1u};
        Pm4Walker type0_walker(real_type0, sizeof real_type0 / sizeof real_type0[0]);
        Pm4Packet type0_packet;
        expect(type0_walker.next(type0_packet), "a genuine type-0 write is a packet");
        expect(type0_packet.type == Pm4Type::TYPE_0, "genuine type-0 keeps its type");
        expect(type0_packet.count == 1u, "genuine type-0 has one payload word");
        expect(type0_packet.payload[0] == 1u, "genuine type-0 payload is data");
        expect(type0_walker.skipped() == 0u, "genuine type-0 is not skipped");
    }

    /* Colour-target extent hint from the CB_COLOR0_CMASK write: the packet is followed
     * by a zero-count NOP and the extent dword (width low16 / height high16).  The
     * walker consumes the NOP and its one body dword, and the next packet decodes. */
    {
        const uint32_t cmask_words[] = {
            0xC0046900u, 0x0000031Fu, 0x00000000u, 0, 0, 0, /* cmask packet: 4 values */
            0xC0001000u, 0x043804BFu,                         /* NOP hint: 1215x1080 */
            0xC0055800u, 0x82C40040u, 0, 0, 0, 0, 0,           /* ACQUIRE_MEM after hint */
        };
        const uint32_t cmask_regs[] = {0x00000000u, 0, 0, 0};
        CbExtentHint hint;
        expect(parseCbExtentHint(0x31Fu, 4u, cmask_regs, cmask_words,
                                 sizeof cmask_words / sizeof cmask_words[0], 6u, 0x01F75680u,
                                 &hint),
               "the NOP extent after CB_COLOR0_CMASK is decoded");
        expect(hint.base == 0x01F75680u && hint.width == 1215u && hint.height == 1080u,
               "the cmask hint carries the base and the 1215x1080 extent");

        Pm4Walker hint_walker(cmask_words, sizeof cmask_words / sizeof cmask_words[0]);
        std::vector<Pm4Packet> hint_packets;
        while (hint_walker.next(packet))
            hint_packets.push_back(packet);
        expect(hint_walker.skipped() == 0u, "the extent NOP hint causes no stray word");
        expect(hint_packets.size() == 3u, "cmask, NOP hint and ACQUIRE_MEM decode");
        if (hint_packets.size() == 3u) {
            expect(hint_packets[1].opcode == Pm4Opcode::NOP && hint_packets[1].offset == 6u &&
                       hint_packets[1].payload[0] == 0x043804BFu,
                   "the extent is the NOP's one body dword");
            expect(hint_packets[2].opcode == Pm4Opcode::ACQUIRE_MEM &&
                       hint_packets[2].offset == 8u &&
                       hint_packets[2].payload[0] == 0x82C40040u,
                   "ACQUIRE_MEM after the extent hint decodes");
        }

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
