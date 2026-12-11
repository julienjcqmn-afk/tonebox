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
- Known gaps: host sample rate must equal the clip's (no resampling yet); stereo clips are mixed to mono; no undo yet.
