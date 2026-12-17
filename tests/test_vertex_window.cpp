/* The vertex-stream window a sequential-index draw copies from one V# buffer.
 *
 * Root cause pinned by this test (pass ps): the guest streams small quads through a
 * shared vertex buffer and advances VGT_INDX_OFFSET (first_vertex) for each draw.  The
 * translated draw path synthesized indices first_vertex..first_vertex+index_count-1 and
 * copied the whole prefix [0, first_vertex+index_count) from v.base.  For the measured
 * 6-index draw with first_vertex 24953 and stride 32 that was 798592 bytes per stream
 * instead of 192; the growing per-slot vertex buffer was reallocated every draw and its
 * predecessor was leaked, reaching 4.8 GB of GTT and VK_ERROR_OUT_OF_DEVICE_MEMORY.
 *
 * The window is now the slice at first_vertex of exactly index_count records, and the
 * synthetic indices start at zero.  The checks below pin the offset, the byte count, the
 * record-count boundary, and the 64-bit overflow refusal.
 */
#include "command_processor.hpp"

#include <cstdint>
#include <cstdio>

using p2gpu::computeSequentialVertexWindow;
using p2gpu::VertexFetchWindow;

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            return 1;                                                              \
        }                                                                          \
    } while (0)

int main(void)
{
    VertexFetchWindow w{};

    /* The streaming draw measured in (ps): first_vertex 24953, 6 indices, stride 32,
     * 30000 records.  The old prefix copy was 32 * (24953 + 6) = 798592 bytes; the
     * fetched slice is 6 records = 192 bytes at byte offset 24953 * 32 = 798496. */
    CHECK(computeSequentialVertexWindow(24953u, 6u, 32u, 30000u, &w));
    CHECK(w.byte_offset == 24953ull * 32ull);
    CHECK(w.byte_offset == 798496ull);
    CHECK(w.bytes == 6u * 32u);
    CHECK(w.bytes == 192u);

    /* first_vertex 0 is the plain sequential case. */
    CHECK(computeSequentialVertexWindow(0u, 6u, 32u, 6u, &w));
    CHECK(w.byte_offset == 0u);
    CHECK(w.bytes == 192u);

    /* The last record the draw needs is first_vertex + index_count - 1; one fewer
     * record is refused, exactly enough is accepted. */
    CHECK(!computeSequentialVertexWindow(24953u, 6u, 32u, 24958u, &w));
    CHECK(computeSequentialVertexWindow(24953u, 6u, 32u, 24959u, &w));

    /* A 32-bit sum of first_vertex + index_count would wrap; the 64-bit check refuses. */
    CHECK(!computeSequentialVertexWindow(0xffffffffu, 6u, 32u, 0xffffffffu, &w));

    /* Zero stride, zero count and a null output are refused. */
    CHECK(!computeSequentialVertexWindow(0u, 6u, 0u, 100u, &w));
    CHECK(!computeSequentialVertexWindow(0u, 0u, 32u, 100u, &w));
    CHECK(!computeSequentialVertexWindow(0u, 6u, 32u, 100u, nullptr));

    fprintf(stderr, "test_vertex_window: ok\n");
    return 0;
}
