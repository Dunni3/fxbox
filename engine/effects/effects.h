// One registration function per effect, listed in engine/src/registry.cpp.
#pragma once

#include "fx/registry.h"

namespace fx {

Registration gainRegistration();
Registration delayRegistration();
Registration biquadRegistration();
Registration lowpassRegistration();
Registration highpassRegistration();
Registration bandpassRegistration();
Registration notchRegistration();
Registration peakRegistration();
Registration lowshelfRegistration();
Registration highshelfRegistration();
Registration allpassRegistration();
Registration onepoleLowpassRegistration();
Registration onepoleHighpassRegistration();
Registration butterLowpassRegistration();
Registration butterHighpassRegistration();
Registration svfRegistration();
Registration combFeedforwardRegistration();
Registration combFeedbackRegistration();
Registration firRegistration();

}  // namespace fx
