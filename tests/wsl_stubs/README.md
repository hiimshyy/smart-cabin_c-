# tests/wsl_stubs

Used only by `tests/build_unit_wsl.sh` (unit tests on a PC / WSL, no board, no NPU SDK).

| File | Replaces | Why |
|---|---|---|
| `cv_imgcodecs_stub.cpp` | `cv::imwrite`, `cv::imread`, `cv::imencode` of `libopencv_imgcodecs` | the codec libraries (GDCM, HDF5, TIFF ...) cannot be installed without root. The stub writes/reads **binary PPM**, so a test can still inspect the saved pixels. It is NOT the production codec: JPEG encoding is not exercised. |
| `coco_stub.cpp` | `coco_animal_name()` of `src/yolo_post.cpp` | that file needs the board's NPU SDK |
| `sdk/awnn_lib.h` | the NPU SDK header pulled in by `yolo_post.h` | declarations only |

OpenCV `core` and `imgproc` are the real libraries (see the script header for how they are fetched).