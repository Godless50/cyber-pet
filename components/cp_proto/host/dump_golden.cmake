# Runs cp_frame_dump on a fixed input and compares stdout with the expected text.
file(WRITE "${WORKDIR}/dump_in.txt"
"AA 55 01 00 04 04 03 02 01 25 4B
\n
aa5502 2a 06 18fc f401 d007 31d3
garbage AA 55 01 00 04 04 03 02 01 25 4C
AA 55 7E 05 02 02 09 E6 4C   aa 55 01 00 00 00 00
FF FF AA AA 55 01 00 04 04 03 02 01 25 4B
AA 55 01 00
")
execute_process(COMMAND "${DUMP}" INPUT_FILE "${WORKDIR}/dump_in.txt"
                OUTPUT_VARIABLE out RESULT_VARIABLE rc)
set(expected
"OK 01 00 4 04030201
OK 02 2a 6 18fcf401d007
ERR
OK 7e 05 2 0209
OK 01 00 4 04030201
ERR
")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "cp_frame_dump exit code ${rc}")
endif()
if(NOT out STREQUAL expected)
    message(FATAL_ERROR "cp_frame_dump output mismatch:\n--- got ---\n${out}\n--- expected ---\n${expected}")
endif()
