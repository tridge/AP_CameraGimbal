# opticalflow

Dependency-free pyramidal Kanade-Lucas-Tomasi (KLT) optical flow, used by
camera-app on every target that sends `OPTICAL_FLOW`.

`opticalflow::KLTTracker` finds Shi-Tomasi corners in the previous frame and
tracks them into the current one with pyramidal Lucas-Kanade. It reports the
mean motion of the tracked corners, weighted by tracking error, in input
pixels (x right, y down). Each step follows the OpenCV 4 function it replaces
(`resize`, `goodFeaturesToTrack`, `buildOpticalFlowPyramid`,
`calcOpticalFlowPyrLK`), with OpenCV's parameters, borders and stopping rules.

- Plain C++17: no exceptions, RTTI or third-party code.
- `init()` allocates everything; `update()` allocates nothing.
- One tracker per thread.

```cpp
opticalflow::KLTTracker tracker;
tracker.init(1152, 648);                       // largest frame to expect
auto r = tracker.update(luma, width, height, stride);
if (r.status == opticalflow::KLTStatus::OK) use(r.flow_x, r.flow_y);
```

camera-app's adapter is `camera_app/src/opticalflow/flow_klt.cpp`.

## Tests

```sh
make -C opticalflow test      # also run by make -C camera_app test
```

The tests move a continuous texture by known sub-pixel amounts and print the
time per frame.
