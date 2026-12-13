# Tonebox notes
- User's request: "a tool like Melodyne". Decisions (2026-12-11): DAW plugin, Logic Pro (use ARA), Apple Silicon Mac,
  Mac builds via GitHub Actions (private repo, needs `gh` login: not set up yet), all edit types, chords as a later
  experimental phase. Original look and name: don't copy Melodyne's UI/branding.
- Phase 1 (engine + CLI + tests) done. Engine = WORLD analysis/resynthesis; untouched audio stays bit-exact;
  resynthesis level is auto-matched (level_fix_db). Tests: build/engine_tests (synthetic voice, all must pass).
- No compilers on the host: build with ./build.sh (Docker image tonebox-dev from Dockerfile.dev).
- Still needed: a real vocal recording from the user for real-world testing.
- Phase 2 (2026-12-11): JUCE 8.0.10 + ARA SDK 2.2.0 (JUCE requires exactly 2.2.0) as git submodules. plugin/: Session
  (background analysis/render, lock-free rendered audio), Editor (piano roll + side panel), ARAPlugin (modification owns a
  Session, playback renderer plays session.rendered(), edits saved in the ARA archive as JSON). Linux builds VST3 only;
  Mac AU+VST3 via .github/workflows/build-mac.yml (runs engine tests + auval). tools/snapshot renders an editor PNG
  (run under xvfb-run in the tonebox-dev container). gh CLI installed at ~/bin/gh; user still has to log in (gh auth login).
- Engine v2 (2026-12-12, user asked: chords, missing vocal notes, stereo, more natural): WORLD is now only used for
  Harvest pitch tracking (run in parallel 10 s pieces). Two modes, chosen automatically (polyphony > 0.3) or via the
  editor's "Detect" menu (saved in the edits JSON as "mode"):
  - voice: notes cut by an optimal piecewise-flat fit of the pitch (dynamic programming) + loudness re-attack split +
    note loudness gate; rendering = TD-PSOLA around pitch marks (untouched resynthesis ~79 dB SNR vs -0.5 dB for the
    old WORLD resynthesis). Defaults in detail::VoiceParams, tuned with tools/tune_voice on the vocadito dataset
    (CC BY 4.0, zenodo 5578807; not in the repo): found 87% of sung notes (old 85%), 70% of shown notes real (old 69%).
  - chords: iterative spectral estimate-and-subtract note finding (whitened spectrum, harmonic following for stretched
    strings, lower-pitch preference, ghost/flicker filters, piece joining); rendering lifts an edited note's harmonic
    share out of each STFT frame and puts it back shifted with phase-locked running phases. No timing/formant edits.
  - Stereo: analysis on the mono mix, edits applied to every channel alike; ARA reads/plays all channels.
  - Moved notes are straightened (drift 0) unless the user set drift (user decision); attack/release keep their wander.
- Record-first takes are stereo (identical sides are kept as mono); project state format 2 stores the channel
  count, format 1 (mono) still loads. Arming preallocates 8 min per channel (~184 MB stereo at 48 kHz).
- Chords limits (2026-12-12): low chords (around C3 and below) are poorly separated at the 4096-point resolution and
  can be heard as lower notes; automatic mode may then call them "voice". A quiet melody note exactly an octave above
  a held chord note is not found. Short faint blips inside held notes are dropped (< 0.3 s, 12 dB under).
- Bar/beat grid (2026-12-13, user: draw only, no snapping): engine/grid.h (tested in engine_tests). ARA mode reads
  Logic's tempo entries + bar signatures from the region sequence's musical context (twice a second); record mode
  uses the play head's bpm/signature/ppq. No tempo info -> seconds ruler.
- Chords "hold" (2026-12-13): established notes continue under louder ones while their own fundamental sounds
  (>= 30 % of their peak); not on overtones of sounding notes. Automatic mode decides chords/voice on detection
  WITHOUT holding (holding made solo voices look polyphonic). Lower-note preference needs an audible fundamental.
- Voice smoothness (2026-12-13), measured with tools/quality (synthetic ideal + warble on vocadito): edge fades mix
  original->resynthesis before the pitch glides; glide capped at half the note; marks follow cycles by
  cross-correlation, then moved onto the pulse (smoothed offset); cubic interpolation; neighbouring cycles blended
  only when lowering (raising measured better with the nearest cycle). Smoothness slider = Edits.transition_ms
  20..250 ms. Upward moves still add ~0.5 dB of harmonic wobble (cycle repeats) - known.
- Known gaps: host sample rate must equal the clip's (no resampling yet); no undo yet.
- Detail levels + note preview (2026-12-13, Jules asked: "3 modes: simple with less notes, more notes, all notes
  including some blobs" and "click a note -> play its audio"). engine: `Detail {simple, normal, all}`,
  `detect_notes(a, detail)`; voice = `voice_params_for(detail)` (simple: penalty x4, min note 0.18 s, gate 14 dB;
  all: penalty x0.4, min note 0.03 s, gate 40 dB, marks notes under the normal limits `Note::small`); chords = same
  idea inside `detect_chord_notes`. On vocadito: simple ~60 %, all ~200 % of the normal note count. Shown in the
  editor as "Notes: Simple / More / All + blobs" (small notes = thin, dimmer blobs). Saved in the edits JSON as
  "detail"; note ids depend on it. Switching level only re-finds notes (no new analysis): Session::moveEdits keeps
  each level's notes+edits, gives a level back its exact edits where the user changed nothing since, and otherwise
  carries edits by time overlap (`carry_edits`, pitch within 1 semitone). A short edited note merged away at Simple
  shows no edit there; it comes back at More.
- Preview: PianoRoll mouseDown (single click, "Play a note when I click it" ticked) -> Session::previewRange(note
  seconds) copies that stretch of the latest render (+30 ms before, +60 ms after, fades) into pv_; mixed in by the
  ARA renderer / Capture only while the transport is stopped (playing cuts it off). pvInUse_ is a try-lock between
  message thread and audio threads. Logic only processes a stopped track when it is selected/"live".
- Windows builds are paused (user, 2026-12-13): build-windows.yml disabled on GitHub, its publish.sh line commented out.
