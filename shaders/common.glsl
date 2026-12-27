layout(local_size_x = 8, local_size_y = 8) in;

layout(push_constant) uniform Push {
    float scale;
    float maxBlurPx;
    float minContrast;
    float hud;
    int swapRB;
} pc;

layout(set = 0, binding = 0) uniform sampler2D colorTex;
layout(set = 0, binding = 1) uniform sampler2D cur4;
layout(set = 0, binding = 2) uniform sampler2D prev4;
layout(set = 0, binding = 3) uniform sampler2D cur16;
layout(set = 0, binding = 4) uniform sampler2D prev16;
layout(set = 0, binding = 5) uniform sampler2D flow16;
layout(set = 0, binding = 6) uniform sampler2D flow4;

float Luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
vec4 Tap(sampler2D s, vec2 uv) { return textureLod(s, uv, 0.0); }
