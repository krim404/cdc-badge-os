Import("env")

# Links the component archives in path order. The framework builder takes them
# from the CMake file API dependency list, whose order is not stable across
# CMake configure runs. Linker flags (-l...) keep their position after the
# archives.
archives = sorted((lib for lib in env["LIBS"] if not isinstance(lib, str)), key=str)
flags = [lib for lib in env["LIBS"] if isinstance(lib, str)]
env.Replace(LIBS=archives + flags)

# Sorting breaks the dependency order of the static archives, so the linker
# resolves them as one group.
env.Replace(_LIBFLAGS="-Wl,--start-group " + env["_LIBFLAGS"] + " -Wl,--end-group")
