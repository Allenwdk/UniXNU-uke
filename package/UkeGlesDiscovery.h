// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// 24A446 libGFXShared reads these from each IOAcceleratorES before adding a
// renderer. The system's Metal renderer consumes our existing MTLDevice; no
// Apple GPU user-client ABI or native AGX renderer is selected.
template<class Accelerator>
static bool ukePublishGlesRenderer(Accelerator *accelerator) {
    return accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer") &&
           accelerator->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer") &&
           accelerator->setProperty("IOGLESDefaultUseMetal", true);
}
