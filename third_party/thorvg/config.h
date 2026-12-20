/* Static vendored ThorVG v1.0.0 configuration (SW rasterizer + SVG + Lottie + PNG/JPG/Raw loaders). */
#pragma once

#define THORVG_VERSION_STRING "1.0.0"
#define THORVG_SW_RASTER_SUPPORT 1
#define THORVG_SVG_LOADER_SUPPORT 1
#define THORVG_LOTTIE_LOADER_SUPPORT 1
#define THORVG_PNG_LOADER_SUPPORT 1
#define THORVG_JPG_LOADER_SUPPORT 1
#define THORVG_FILE_IO_SUPPORT 1
#define THORVG_THREAD_SUPPORT 1
#define THORVG_PARTIAL_RENDER_SUPPORT 1

#if defined(_WIN32) && !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN 1
#endif
