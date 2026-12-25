shader_type canvas_item;
// Demonstration only. The webcam interface itself never changes colours.

uniform int effect : hint_range(0, 2) = 0;
uniform float strength : hint_range(0.0, 1.0) = 1.0;

void fragment() {
	vec3 original = texture(TEXTURE, UV).rgb;
	vec3 changed = original;
	if (effect == 1) {
		// Every colour becomes its opposite.
		changed = vec3(1.0) - original;
	} else if (effect == 2) {
		// Light and dark swap, but each colour keeps its hue.
		float high = max(original.r, max(original.g, original.b));
		float low = min(original.r, min(original.g, original.b));
		changed = original + vec3(1.0 - high - low);
	}
	COLOR = vec4(mix(original, changed, strength), 1.0);
}
