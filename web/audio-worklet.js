
class GBCAudioProcessor extends AudioWorkletProcessor {
    constructor() {
        super();

        this.capacity = 32768;
        this.left = new Float32Array(this.capacity);
        this.right = new Float32Array(this.capacity);

        this.readPosition = 0;
        this.writePosition = 0;
        this.muted = false;

        // APU produces 44100 Hz. AudioWorklet output uses the actual AudioContext sample rate.
        this.step = 44100 / sampleRate;

        this.port.onmessage = event => {
            const msg = event.data;

            if (msg.type === "mute") {
                this.muted = !!msg.value;
                return;
            }

            if (msg.type === "clear") {
                this.readPosition = 0;
                this.writePosition = 0;
                return;
            }

            if (msg.type !== "pcm") return;

            const samples = msg.samples;
            const frames = samples.length >> 1;

            for (let i = 0; i < frames; i++) {
                // Keep the newest audio if the producer temporarily gets ahead.
                if (this.writePosition - this.readPosition >= this.capacity - 1) {
                    this.readPosition++;
                }

                const index = this.writePosition % this.capacity;

                this.left[index] = samples[i * 2];
                this.right[index] = samples[i * 2 + 1];

                this.writePosition++;
            }
        };
    }

    process(inputs, outputs) {
        const output = outputs[0];

        if (!output || output.length < 2) return true;

        const outL = output[0];
        const outR = output[1];

        for (let i = 0; i < outL.length; i++) {
            const available = this.writePosition - this.readPosition;

            if (available < 2) {
                outL[i] = 0;
                outR[i] = 0;
                continue;
            }

            const p = this.readPosition;
            const index0 = Math.floor(p) % this.capacity;
            const index1 = (index0 + 1) % this.capacity;
            const fraction = p - Math.floor(p);

            const l = this.left[index0] * (1 - fraction) + this.left[index1] * fraction;

            const r = this.right[index0] * (1 - fraction) + this.right[index1] * fraction;

            outL[i] = this.muted ? 0 : l;
            outR[i] = this.muted ? 0 : r;

            this.readPosition += this.step;
        }

        // Compact the position occasionally to avoid unnecessarily large floating-point counters.
        if (this.readPosition > this.capacity * 4) {
            const shift = Math.floor(this.readPosition / this.capacity) * this.capacity;

            this.readPosition -= shift;
            this.writePosition -= shift;
        }

        return true;
    }
}

registerProcessor("gbc-audio", GBCAudioProcessor);
