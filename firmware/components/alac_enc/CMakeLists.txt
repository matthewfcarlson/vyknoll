idf_component_register(
    SRCS "src/alac_enc.c"
         "third_party/alac/ag_enc.c" "third_party/alac/dp_enc.c"
         "third_party/alac/matrix_enc.c" "third_party/alac/ALACBitUtilities.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "third_party/alac"
    PRIV_REQUIRES heap)
# Runs for every packet on the audio core: -O2 whatever the project's level.
# Apple's code is third-party; keep its warnings out of our build.
set_source_files_properties(src/alac_enc.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(
    third_party/alac/ag_enc.c third_party/alac/dp_enc.c
    third_party/alac/matrix_enc.c third_party/alac/ALACBitUtilities.c
    PROPERTIES COMPILE_OPTIONS "-w;-O2")
