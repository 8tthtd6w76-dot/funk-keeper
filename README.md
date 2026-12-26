# FUNK KEEPER

Music games for kids on the M-VAVE FM-1 pocket synth: hear a riff or a beat, play it back, get a timing score. Made with [foma](https://github.com/konsumer/foma).

Try it in the browser, and install it on the FM-1 from Chrome or Edge: <https://8tthtd6w76-dot.github.io/funk-keeper/>

## Play

The keyboard is four color zones, matching the four columns on the screen. HOME always goes back.

The first time it starts, nine short lessons show how it works by letting you do it (HOME skips them). SEL on the home
screen opens HOW TO: START (those lessons), GAMES (a guide to each game), MUSIC (a beat, a bass line and your first loop,
key by key) and TIPS.

- **Copy**: a riff that grows by one note each round. Play it back.
- **Beat**: hear a drum beat once, four clicks, then play it back in time.
- **Duel**: one player makes a riff of up to 8 notes, the other copies it, then they swap.
- **Jam**: play over the band. KNOB 3 changes the sound (bass, clav, brass, wah, drums), PLAY turns the band on or off,
  REC records into a two-bar loop, on top of what is there, SEL erases it. The loop is gone when you leave Jam.

On the home screen KNOB 1 sets the level, KNOB 2 the speed, and EDIT starts the timing setup (tap along with the
clicks). After a round: ME plays back your answer, SONG the original, BOTH the two together.

## Develop

Only Docker is needed:

```sh
./fm1 dev          # http://localhost:8000: the emulator, the installer, the rescue; rebuilds when you save
./fm1 build        # build/funk-keeper-VERSION.fwsc
```

The firmware is in `src/`; what it can call is in [platform/fm1.h](platform/fm1.h). Name, version and package
identity: [firmware.json](firmware.json). The rules of the chip (no floats, keep `audio()` short, ...) are in
[foma's README](https://github.com/konsumer/foma#the-rules-of-the-chip).

Every push to `main` publishes the emulator and the installer to GitHub Pages (Settings → Pages → Source: GitHub
Actions); a tag (`v0.2`) also makes a release with the `.fwsc`.

Installing firmware is at your own risk. If the FM-1 does not start, hold OCT- while switching it on (the USB rescue),
then install from the page.

## License

GPL-3.0-only. Credits and third-party parts: [LICENSING.md](LICENSING.md).
