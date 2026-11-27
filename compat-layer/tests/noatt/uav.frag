#version 450
layout(std430, binding = 0) buffer B { uint count; } b;
void main() { atomicAdd(b.count, 1u); }
