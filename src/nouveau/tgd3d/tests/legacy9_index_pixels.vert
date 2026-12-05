#version 450
layout(location=0) in vec3 position;
layout(location=1) in vec2 shift;
layout(location=0) out vec3 tint;
void main() {
   gl_Position = vec4(position.xy * 0.75 + shift, 0.5, 1.0);
   tint = vec3(position.z, position.x * 0.5 + 0.5, 0.3 + float(gl_InstanceIndex) * 0.4);
}
