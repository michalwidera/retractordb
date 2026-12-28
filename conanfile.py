"""Module required for conan build system."""
from conan import ConanFile
from conan.tools.cmake import CMake, CMakeToolchain, CMakeDeps, cmake_layout
from conan.tools.files import collect_libs, copy, load

import os

class Retractor(ConanFile):
    """This class is required for conan file build system."""
    name = "retractordb"
    url = "https://retractordb.com"

    def set_version(self):
        # Jedyne źródło prawdy o wersji: plik VERSION w korzeniu repo (wspólny z
        # CMakeLists.txt i Dockerfile). NIE wpisywać wersji na sztywno.
        self.version = load(self, os.path.join(self.recipe_folder, "VERSION")).strip()

    topics = ("time-series", "database", "timeseries", "rdb", "retractordb", "iot", "monitoring", "analytics")

    generators = ("CMakeToolchain","CMakeDeps","VirtualBuildEnv")
    settings = ("os", "compiler", "build_type", "arch")
    license = "MIT"
    author = "Michal Widera"
    description = "RetractorDB - time series database and data processing engine"
    homepage = "https://retractordb.com"
    # Siatka zgodności licencyjnej jest w MATRIX_LICENSE.md.
    requires = (
        "boost/1.92.0",
        "gtest/1.18.0",
        "antlr4-cppruntime/4.13.2",
        "antlr4/4.13.1",
        "spdlog/1.17.0",
        "openjdk/21.0.1",
        "magic_enum/0.10.0",
        "tomlplusplus/3.4.0"
    )
    # Poprzednie wersje w cache obrazu CI, dla galezi sprzed podbicia. Boost 1.91.0
    # ma przy tym wlasny wpis without_stacktrace w default_options - usuwac razem.
    additional_docker_requires = (
        "boost/1.91.0",
        "magic_enum/0.9.8"
    )
    testing = []
    package_type = "application"

    default_options = {
        "boost/*:shared": False,
        "boost/*:multithreading": True,
        "spdlog/*:header_only": True,
        # Boost compiled libraries used by this project
        "boost/*:without_container": False,
        "boost/*:without_program_options": False,
        "boost/*:without_regex": False,
        "boost/*:without_system": False,
        # Boost compiled libraries not used - disabled to reduce build time
        "boost/*:without_atomic": True,
        "boost/*:without_charconv": True,
        "boost/*:without_chrono": True,
        "boost/*:without_cobalt": True,
        "boost/*:without_context": True,
        "boost/*:without_contract": True,
        "boost/*:without_coroutine": True,
        "boost/*:without_date_time": True,
        "boost/*:without_fiber": True,
        "boost/*:without_filesystem": True,
        "boost/*:without_graph": True,
        "boost/*:without_graph_parallel": True,
        "boost/*:without_iostreams": True,
        "boost/*:without_json": True,
        "boost/*:without_locale": True,
        "boost/*:without_log": True,
        "boost/*:without_math": True,
        "boost/*:without_mpi": True,
        "boost/*:without_nowide": True,
        "boost/*:without_process": True,
        "boost/*:without_python": True,
        "boost/*:without_random": True,
        "boost/*:without_serialization": True,
        # src/rdb/lib/stackTrace.cc bierze Boost.Stacktrace z samych naglowkow, a od
        # Boosta 1.92 skompilowane biblioteki psuja mu slad: cel boost::boost linkuje
        # wszystkie warianty naraz i pusta collect() z boost_stacktrace_noop wygrywa
        # z nasza funkcja inline (pilnuje tego ut_stackTrace). Wyjatek dla 1.91.0
        # utrzymuje package_id, ktorego szukaja galezie sprzed podbicia.
        "boost/*:without_stacktrace": True,
        "boost/1.91.0:without_stacktrace": False,
        "boost/*:without_test": True,
        "boost/*:without_thread": True,
        "boost/*:without_timer": True,
        "boost/*:without_type_erasure": True,
        "boost/*:without_url": True,
        "boost/*:without_wave": True,
        "boost/*:without_wserialization": True,
    }

    def layout(self):
        """Choose cmake_layout output."""
        cmake_layout(self, src_folder=".")

    def build_requirements(self):
        # PODLOGA, nie zamrozenie: dryft w gore jest dozwolony, zejscie ponizej
        # nie. Dawne [>=3.25] pozwalalo swiezemu kontenerowi CI wziac wersje, dla
        # ktorej zachowania polityk nie byly w tym drzewie ustalone - 2026-08-18
        # wyszlo to jako CMP0219 (polityka od 4.4), widoczne wylacznie w CI.
        # Prog trzyma sie razem z RDB_CMAKE_MIN_VERSION w scripts/buildrdb.sh
        # i z zakresem cmake_minimum_required(VERSION 3.20...4.4) w CMakeLists.
        self.tool_requires("cmake/[>=4.4.2]")

    def package(self):
        cmake = CMake(self)
        cmake.install()
        copy(self, "LICENSE", self.source_folder, os.path.join(self.package_folder, "licenses"))

    def package_info(self):
        """Set libraries required for compile and execute."""
        self.cpp_info.libs = collect_libs(self)
        # librt i libdl sa bibliotekami glibc. Na macOS ich nie ma jako osobnych
        # plikow: clock_gettime, shm_open i dlopen siedza w libSystem, ktora
        # dolinkowuje sie do kazdego programu automatycznie. "-lrt" konczy sie
        # tam bledem "library not found for -lrt", wiec lista musi byc zalezna
        # od systemu. libpthread na macOS istnieje jako dowiazanie do libSystem,
        # wiec zostaje wszedzie - jest nieszkodliwa i upraszcza warunek.
        if self.settings.os == "Macos":
            self.cpp_info.system_libs = ["pthread"]
        else:
            self.cpp_info.system_libs = ["pthread", "rt", "dl"]

    def build(self):
        """Build."""
        cmake = CMake(self)
        cmake.configure()
        cmake.build()
