# libm17 (https://github.com/M17-Project/libm17), the M17 Project's C implementation of the RF stack.
# The files are used as they come from the project; include this file and add ${LIBM17_SOURCES} to the target.
set(LIBM17_DIR ${CMAKE_CURRENT_LIST_DIR}/libm17)
set(LIBM17_SOURCES
    ${LIBM17_DIR}/m17.c
    ${LIBM17_DIR}/encode/convol.c
    ${LIBM17_DIR}/encode/symbols.c
    ${LIBM17_DIR}/decode/viterbi.c
    ${LIBM17_DIR}/decode/symbols.c
    ${LIBM17_DIR}/phy/sync.c
    ${LIBM17_DIR}/phy/slice.c
    ${LIBM17_DIR}/phy/interleave.c
    ${LIBM17_DIR}/phy/randomize.c
    ${LIBM17_DIR}/math/rrc.c
    ${LIBM17_DIR}/math/math.c
    ${LIBM17_DIR}/math/golay.c
    ${LIBM17_DIR}/payload/lich.c
    ${LIBM17_DIR}/payload/call.c
    ${LIBM17_DIR}/payload/crc.c
    ${LIBM17_DIR}/payload/lsf.c)
