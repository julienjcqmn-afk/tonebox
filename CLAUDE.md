# Tonebox notes
- User's request: "a tool like Melodyne". Decisions (2026-12-11): DAW plugin, Logic Pro (use ARA), Apple Silicon Mac,
  Mac builds via GitHub Actions (private repo, needs `gh` login: not set up yet), all edit types, chords as a later
  experimental phase. Original look and name: don't copy Melodyne's UI/branding.
- Phase 1 (engine + CLI + tests) done. Engine = WORLD analysis/resynthesis; untouched audio stays bit-exact;
  resynthesis level is auto-matched (level_fix_db). Tests: build/engine_tests (synthetic voice, all must pass).
- No compilers on the host: build with ./build.sh (Docker image tonebox-dev from Dockerfile.dev).
- Still needed: a real vocal recording from the user for real-world testing.
