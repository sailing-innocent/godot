#pragma once

// HatFactory Generic C++ Profiling & Tracy Instrumentation Facade.
//
// Zero gameplay concepts. Compiles cleanly out-of-the-box with zero external
// dependencies; define `HF_ENABLE_TRACY` (or `TRACY_ENABLE`) when linking
// TracyClient to automatically forward every C++ & GDScript UI/Engine zone,
// counter plot, and frame mark straight into Tracy Profiler!

#if defined(HF_ENABLE_TRACY) || defined(TRACY_ENABLE)
#include <tracy/Tracy.hpp>
#define HF_TRACY_ACTIVE 1
#define HF_TRACY_ZONE_SCOPED ZoneScoped
#define HF_TRACY_ZONE_N(name_literal) ZoneScopedN(name_literal)
#define HF_TRACY_PLOT(name_literal, val) TracyPlot(name_literal, static_cast<double>(val))
#define HF_TRACY_FRAME_MARK FrameMark
#else
#define HF_TRACY_ACTIVE 0
#define HF_TRACY_ZONE_SCOPED ((void)0)
#define HF_TRACY_ZONE_N(name_literal) ((void)0)
#define HF_TRACY_PLOT(name_literal, val) ((void)0)
#define HF_TRACY_FRAME_MARK ((void)0)
#endif
