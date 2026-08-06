# Check for Nettle v4 or later.
# If found, HAVE_NETTLE and HAVE_NETTLE_4 will be set.
#
# Nettle 4.0 removed the length parameter from the *_digest() functions,
# so earlier versions are not supported.

FUNCTION(CHECK_NETTLE_4)
	FIND_PACKAGE(NETTLE)
	SET(HAVE_NETTLE ${NETTLE_FOUND})
	SET(HAVE_NETTLE ${NETTLE_FOUND} PARENT_SCOPE)
	SET(NETTLE_FOUND ${NETTLE_FOUND} PARENT_SCOPE)
	IF(HAVE_NETTLE)
		INCLUDE(CheckCSourceCompiles)
		SET(CMAKE_REQUIRED_INCLUDES ${NETTLE_INCLUDE_DIRS})
		SET(CMAKE_REQUIRED_LIBRARIES ${NETTLE_LIBRARY})
		CHECK_C_SOURCE_COMPILES("
#include <nettle/version.h>
#if NETTLE_VERSION_MAJOR < 4
#  error Nettle 4.0 or later is required.
#endif
int main(void) { return 0; }
" HAVE_NETTLE_4)
		IF(NOT HAVE_NETTLE_4)
			MESSAGE(FATAL_ERROR "Nettle 4.0 or later is required.")
		ENDIF(NOT HAVE_NETTLE_4)
		SET(HAVE_NETTLE_4 ${HAVE_NETTLE_4} PARENT_SCOPE)
	ENDIF(HAVE_NETTLE)
ENDFUNCTION(CHECK_NETTLE_4)
