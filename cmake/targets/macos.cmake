# macos specific target definitions

# Build a single standalone arm64 Mach-O executable (no nested .app bundle) so the enclosing
# LinkPulse.app shares a single macOS TCC identity.
set_target_properties(sunshine PROPERTIES
        OUTPUT_NAME "linkpulse-mac-engine")

# Tell linker to dynamically load these symbols at runtime, in case they're unavailable:
target_link_options(sunshine PRIVATE -Wl,-U,_CGPreflightScreenCaptureAccess -Wl,-U,_CGRequestScreenCaptureAccess)
