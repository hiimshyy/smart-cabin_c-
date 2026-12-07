#pragma once
extern "C" {
typedef struct Awnn_Context Awnn_Context_t;
void awnn_init(void);
void awnn_uninit(void);
Awnn_Context_t* awnn_create(const char* path);
void awnn_destroy(Awnn_Context_t* ctx);
void awnn_set_input_buffers(Awnn_Context_t* ctx, void** buffers);
void awnn_run(Awnn_Context_t* ctx);
float** awnn_get_output_buffers(Awnn_Context_t* ctx);
}
