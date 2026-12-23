#pragma once

// Build settings websocketpp needs. Include this before any websocketpp header.

#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif

// MSVC reports __cplusplus as 199711L unless /Zc:__cplusplus is given, which
// makes websocketpp fall back to Boost. Tell it the C++11 library is there.
#if defined(_MSC_VER) && !defined(_WEBSOCKETPP_CPP11_STL_)
#define _WEBSOCKETPP_CPP11_STL_
#endif
