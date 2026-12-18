# Remote video decoder limit by platform

## Goal

Decode up to eight remote video streams concurrently on native macOS, Windows and Linux builds while keeping the existing four-stream cap on iOS (including iOS-on-Mac/TestFlight) and Android. When a participant leaves, the next packet from a previously unserved stream may claim the freed slot.

## Plan and status

1. **Choose the limit in the media platform source set** — desktop: 8; iOS and Android: 4. Keep the policy internal to `modules/media`; do not add a product-facing API. **Implemented.**
2. **Use the platform limit when a media session is created** and apply it to the existing remote-decoder admission check. Do not change codec time budgets. **Implemented.**
3. **Add deterministic media-engine coverage** for the platform value, the cap, continuity of admitted streams, and a new stream taking a slot after a participant leaves. **Implemented; not run here because the app owner is coordinating the shared build.**
4. **Review patch and formatting.** **Pending.**

## Validation

- Unit test is playback-only and injects a deterministic codec; it does not open a camera or microphone.
- Linux, macOS, Windows, iOS, and Android CI compile the selected platform source. The media test asserts the expected limit selected by CMake and exercises the same admission path on that target.
- Real calls with eight active desktop video streams have not been tested on hardware; platform codec capacity and frame rate remain a manual validation item.

## Release and app integration

The app consumes this code through its `pp-cpp-comms` pin. After this dependency change is merged and a release tag is cut, the app needs a pins-only PR to use that tag; editing the app's fetched `_deps` copy does not update the app source or pin.
