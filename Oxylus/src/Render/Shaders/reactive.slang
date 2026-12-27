module reactive;

import common;

// how little the upscaler keeps of the frames before where something of this alpha blends. The original asks for no more
// than this, so that it never forgets all of them
public func to_reactive(f32 alpha) -> f32 {
    return min(alpha, 0.9);
}
