idf_component_register(
    SRCS "src/audio_file.c" "src/audio_meta.c" "src/dr_impl.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "third_party"
    PRIV_REQUIRES heap)
# dr_libs is third-party code; keep its warnings out of our build.
set_source_files_properties(src/dr_impl.c PROPERTIES COMPILE_OPTIONS "-w;-O2")
