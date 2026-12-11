# Tonebox

Note-based pitch, timing, formant and volume editor for single-voice audio, in the spirit of
Melodyne (original design). Phase 1: the engine + a command-line tool. Next: a Logic Pro plugin
(AU/VST3 with ARA, built on GitHub's Mac runners), then experimental chord editing.

Build (inside Docker, no compilers needed on the host): `./build.sh`, then `build/engine_tests`.

    build/tonebox analyze in.wav [notes.json]
    build/tonebox render  in.wav edits.json out.wav
    build/tonebox tune    in.wav out.wav --key C --scale major [--amount 1] [--drift 1]

edits.json: `{"notes":[{"id":3,"pitch_shift":2,"drift":0,"vibrato":1,"formant":0,"gain_db":0,"time_shift":0,"stretch":1}]}`

Third party: WORLD vocoder (modified BSD, third_party/World), nlohmann/json (MIT).
