set_languages("c++23")
set_arch("x64")

target("BdsLauncher")
    set_kind("binary")
    add_files("src/*.cpp")
    add_links("user32")
    set_rundir(".")
    add_ldflags("/SUBSYSTEM:CONSOLE")