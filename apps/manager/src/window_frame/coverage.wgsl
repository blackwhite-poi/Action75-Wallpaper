struct Varyings {
    @builtin(position) position: vec4f,
    @location(0) local: vec2f,
};

@vertex
fn vertex(@builtin(vertex_index) v: u32, @builtin(instance_index) corner: u32) -> Varyings {
    let uv = vec2f(f32((v << 1u) & 2u), f32(v & 2u));
    let origin = vec2f(f32(corner & 1u), f32((corner >> 1u) & 1u));
    var out: Varyings;
    out.position = vec4f(uv * vec2f(2, -2) + vec2f(-1, 1), 0., 1.);
    out.local = select(uv + origin - 1., vec2f(2.), corner == 4u);
    return out;
}

@fragment
fn fragment(in: Varyings) -> @location(0) vec4f {
    // The square viewport has one unit per radius. Its linear derivative
    // gives an exact physical-pixel scale even at half-pixel radii.
    let pixel = max(abs(dpdx(in.local.x)), 0.00001);
    let distance = (1. - length(in.local)) / pixel;
    // Symmetric filtering keeps the 50% contour on the shadow's circle.
    // Narrow the filter at the tangent to meet the pixel-aligned sides.
    let tangent = min(abs(in.local.x), abs(in.local.y));
    let width = mix(0.5, 0.88, smoothstep(0., 0.19, tangent));
    let coverage = smoothstep(-width, width, distance);
    return vec4f(0., 0., 0., coverage);
}
