# Determine CPU and Operating System for GCC
#  ADM_BIG_ENDIAN  - big endian CPU detected
#  ADM_BSD_FAMILY  - BSD family operating system was detected
#  ADM_CPU_ARMEL   - ARM (min ARCH5) el
#  ADM_CPU_ARM64   - ARM v8 CPU was detected
#  ADM_CPU_64BIT   - 64-bit CPU was detected
#  ADM_CPU_X86     - x86 CPU architecture was detected
#  ADM_CPU_X86_32  - x86 32-bit CPU architecture was detected
#  ADM_CPU_X86_64  - x86 64-bit CPU architecture was detected

MACRO(PERFORM_SYSTEM_TEST testFile testName testSupportedVarName)
	IF(${ARGC} EQUAL 4)
		SET(testFlags ${ARGV3})
	ELSE()
		SET(testFlags "")
	ENDIF()

	ADM_COMPILE(${testFile} "${testFlags}" "" "" ${testSupportedVarName} outputTest)

	IF(${testSupportedVarName})
		SET(testResult "Yes")
	ELSE()
		SET(testResult "No")
	ENDIF()

	IF(${testSupportedVarName} OR VERBOSE)
		MESSAGE(STATUS "Checking if compiler supports ${testName} - ${testResult}")
	ENDIF()

	IF(NOT ${testSupportedVarName} AND VERBOSE)
		MESSAGE("Error Message: ${outputTest}")
	ENDIF()
ENDMACRO()

INCLUDE(TestBigEndian)

MESSAGE(STATUS "Checking Compiler support")
MESSAGE(STATUS "*************************")

########################################
# Check OS support
########################################
IF(UNIX)
	PERFORM_SYSTEM_TEST(os_bsd_check.cpp "BSD family" BSD_SUPPORTED)

	IF(BSD_SUPPORTED)
		SET(ADM_BSD_FAMILY 1)
	ENDIF()
ENDIF()

########################################
# Check CPU support
########################################
IF(NOT MSVC)
        PERFORM_SYSTEM_TEST(cpu_x86-64_check.cpp "x86 64-bit" X86_64_SUPPORTED)

        IF(CMAKE_SIZEOF_VOID_P EQUAL 8)
	        SET(ADM_CPU_64BIT 1)
        ENDIF()

        IF(X86_64_SUPPORTED)
	        SET(ADM_CPU_X86 1)
	        SET(ADM_CPU_X86_64 1)
        ELSE()
	        PERFORM_SYSTEM_TEST(cpu_x86_check.cpp "x86 32-bit" X86_32_SUPPORTED)
        
	        IF(X86_32_SUPPORTED)
		        SET(ADM_CPU_X86 1)
		        SET(ADM_CPU_X86_32 1)
	        ELSE()
                    PERFORM_SYSTEM_TEST(cpu_armel_check.cpp "ARM EL" ARMEL_SUPPORTED)
                    IF(ARMEL_SUPPORTED)
                        SET(ADM_CPU_ARMEL 1)
                    ELSE()
                        PERFORM_SYSTEM_TEST(cpu_arm64_check.cpp "ARM64" ARM64_SUPPORTED)
                        IF(ARM64_SUPPORTED)
                            SET(ADM_CPU_ARM64 1)
                        ELSE()
                            PERFORM_SYSTEM_TEST(cpu_riscv_check.cpp "RISCV" RISCV_SUPPORTED)
                            IF(RISCV_SUPPORTED)
                                SET(ADM_CPU_RISCV 1)					
                                SET(ADM_CPU_RISCV_64 1)
							ELSE()
								PERFORM_SYSTEM_TEST(cpu_loong64_check.cpp "LOONGARCH64" LOONG64_SUPPORTED)
								IF(LOONG64_SUPPORTED)
									SET(ADM_CPU_LOONGARCH64 1)
								ELSE()
									PERFORM_SYSTEM_TEST(cpu_ppc64_check.cpp "PowerPC 64-bit" PPC64_SUPPORTED)
									IF(PPC64_SUPPORTED)
										SET(ADM_CPU_PPC64 1)
									ENDIF()
								ENDIF()
                            ENDIF()
                        ENDIF()
                    ENDIF()
	        ENDIF()
        ENDIF()

        IF(NOT ADM_CPU_X86_32 AND NOT ADM_CPU_X86_64 AND NOT ADM_CPU_ARMEL AND NOT ADM_CPU_ARM64 AND NOT ADM_CPU_RISCV AND NOT ADM_CPU_RISCV_64 AND NOT ADM_CPU_LOONGARCH64 AND NOT ADM_CPU_PPC64)
	        MESSAGE(FATAL_ERROR "CPU not supported")
        ENDIF()

        TEST_BIG_ENDIAN(CMAKE_WORDS_BIGENDIAN)

        IF(CMAKE_WORDS_BIGENDIAN)
	        SET(ADM_BIG_ENDIAN 1)
        ENDIF()
ELSE()
        MESSAGE(STATUS "Microsoft compiler,  assuming 64 bits x86")
        SET(ADM_CPU_64BIT 1)
        SET(ADM_CPU_X86 1)
        SET(ADM_CPU_X86_64 1)
		ADD_DEFINITIONS("-D__STDC_LIMIT_MACROS")
		# NB: the stack size used to be requested here as
		#   ADD_DEFINITIONS("/F40000000 -D__STDC_LIMIT_MACROS")   # increase stack to 4M
		# /F is a cl option that only has an effect when cl drives the link, which never
		# happens with CMake (compile = /c, link = link.exe), so it was inert there - but
		# it landed on *every* compile line, including the resource-compiler step, where
		# rc.exe rejects it ("invalid option, /F40000000") as soon as the Ninja generator
		# is used (MSBuild's RC rule ignores the definitions). Ask the linker instead:
		#   SET(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /STACK:4000000")
		# (the GUI already gets /STACK:4000000 in Debug, see
		#  avidemux/qt4/cmake/adm_win32_vs.cmake)
ENDIF()

MESSAGE("")
