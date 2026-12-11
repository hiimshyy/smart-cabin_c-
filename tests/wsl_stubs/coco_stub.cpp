// Test-only (tests/build_unit_wsl.sh): coco_animal_name() without the NPU-bound rest of
// src/yolo_post.cpp, which needs the board SDK. Same names as the real function.
#include <yolo_post.h>

const char* coco_animal_name(int class_id) {
    return class_id == 16 ? "dog" : class_id == 15 ? "cat" : "animal";
}