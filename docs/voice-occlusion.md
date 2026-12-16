# Proximity voice through walls

Server resources can enable wall checks for all listeners, including players
who join later. The setting is off by default and lasts until the next call
or server restart.

```ts
Voice.setOcclusion(true);
```

Call `Voice.setOcclusion(false)` to turn the checks off. A non-boolean
argument throws. The setting travels in the existing world state bag. No
speaker positions or ray results need to travel back to the server.

On clients using the game's FMOD mixer, each audible talker behind solid
cover gets the same 1 kHz low-pass filter and 4.5 dB reduction as a
[closed visor](voice-visor.md). The effect fades over 100 ms. A visor and a
wall together apply it once. Opening a door clears the wall effect while a
closed visor continues to muffle the speaker. Voice tiers, mute settings
and the listener's volume stay unchanged. Fallback playback is unaffected.

The client traces from the configured voice listener (camera or character)
to the talker's head. CryPhysics uses the same visibility rules as nametags,
including physical doors and terrain. A single ray tests direct cover. It
does not measure wall thickness or model sound around corners.

Each playback slot remembers the avatar's network ID. The client looks it
up directly and checks that the avatar still belongs to the speaker. If a
binding is missing, one pass over the replicated entities resolves all
missing speakers. A change of avatar or loss of placement clears cover.

The game thread checks at most one talker per voice update, rotating among
the six playback slots. Each continuously placed avatar waits at least
100 ms between probes. Physics and networking stay off the mixer thread.
