# Options catalog

Every setting the client has, grouped by what it changes rather than where it lives. In game, the
player-facing ones are under **Config › Advanced** (`host/modern.c`), in nine pages: Display,
Graphics, Shadows, Lighting, Atmosphere, Water, Interface, Gamepad and Addons. The tree is at the end.

Sources, as the tables abbreviate them:

- **Menu**: its row under Config › Advanced, as *page › row* (a group heading in brackets)
- **fx**: its key in `fx.txt` (`runtime/portable/gfx/gfx_fx.c`), also `FFXI_FX_<KEY>` in the environment; read again while the game runs. An `FFXI_FX_<KEY>` value beats the same key in the fx file
- **CLI**: a `host64` flag (`host/host64.c`)
- **App**: an app-bundle default (`app_default`, read when the flag is absent)
- **Env**: an `FFXI_*` environment variable

Not every addition works on every client build. `recomp/meta/features.json` gives each one the builds it
works on (a first or last build, a list, or the hooks and patches it needs from `recomp/meta/builds.json`).
A build's own entry there can override it. A feature that does not apply to the running build is
never switched on, whatever the menu, `fx.txt` or the command line say:

- the log says which and why
  (`[recomp] feature draw_distance off for build 2009-07-09: needs a client from 2025-11-12 or later`);
- `host64 --features` prints the table as JSON;
- `runtime.json` beside a build carries it for the launcher.

See [Features by client build](#features-by-client-build) at the end.

Defaults are the code's. `fx` is on (1). `FFXI_FX=0` turns every scene effect off, and the keys below it keep
their values for when it is on. Android builds have no Graphics, Shadows, Lighting, Atmosphere or
Water page and no Display › FPS Counter row; Addons shows only with `--android-addons 1`.

---

## 1. Display

| Setting | Menu | fx | CLI | App | Default / range |
|---|---|---|---|---|---|
| Window mode | Display › [Window] Window Mode | | | `FFXIWindowMode` | Windowed / Borderless / Full |
| Fullscreen space | | | | `FFXIFullscreenSpace` | |
| Resolution | Display › [Window] Resolution | | | `FFXIResolution` | list |
| UI scale | Display › [Scaling] UI Scale | | | `FFXIMenuResolution` | list |
| Interface shape | Display › [Scaling] Interface Shape | | `--ui-aspect` | `FFXIUIAspect` | off; Full / 16:9 / 4:3 |
| Background (world) resolution | | | | `FFXIBackground` | The world is drawn at the window's size times `render_scale` (below). `FFXI_WORLD_SIZE=<w>x<h>` sets another size; `FFXI_WORLD_SIZE=config` uses the settings file's (2048 / 4096 / 6144 / 8192, next start). Not on the Wii or Switch |
| Frame rate | Display › [Performance] Frame Rate | | `--fps-divisor`, `--fps-limit` | | 30 (as shipped), 60 (default), 120, 144 or Uncapped (the last three only in game builds with frame sites in `recomp/meta/builds.json`, from `tools/version/frame_sites.py`; in others `--fps-divisor 0` is the game's own uncapped pacing, the world as fast as the frames). 60, 120 and 144 run uncapped held to that rate (60 only in those builds; in others it is the game's own pacing) (`--fps-limit n`; `FFXI_FPS_LIMIT=n` overrides); 30 does too where frames are timed to the display (`FFXI_DISPLAY_PACE`, [running.md](running.md#environment-variables)); uncapped keeps the world at its speed. `FFXI_VSYNC=0` lets it past the display. Behind another app, uncapped is held to 30 (`FFXI_BG_FPS`). The menus before the game keep the pace they have at 30 fps |
| FPS counter | Display › [Performance] FPS Counter | `fps` | | | 1 shown |
| GPU pick (Vulkan) | | | | | `FFXI_GPU` env |

## 2. Image quality and color

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Anti-aliasing | Graphics › [Quality] Anti-Aliasing | `aa` | 0 off, 1 FXAA (default; Metal, Direct3D 12, Vulkan). On Metal FXAA runs on every frame not through MetalFX's temporal scaler: at `render_scale` 1, and below it with `upscale` off or spatial |
| Texture filtering | Graphics › [Quality] Texture Filtering | `aniso` | 16 (1/4/8/16) |
| Overall quality | Graphics › [Quality] Overall Quality | | Classic / Low / Medium / Max set the scene renderer and post effects (`scene`, `scene_hdr`, `tonemap`, `scene_shadows`, `shadow_softness`, `shadow_soft_q`, `scene_shadow_size`, `scene_lamps`, `scene_lamp_shadows`, `scene_gi`, `scene_gi_q`, `scene_ao`, `scene_ao_q`, `scene_spec`, `post_shafts`, `post_bloom`, `post_dof`). Low: lit per vertex, nothing else; Medium: per pixel, HDR, hard sun shadows (1536 maps), lamps (2 shadowed), occlusion low, highlights, shafts, bloom; Max: as tools/replay/showcase-fx.txt; Classic: the game as it shipped, the original renderer (`scene` 0) with every added effect off, `sharpen`, `grade`, `aa`, `water`, `fog_volume`, `grass`, `scene_lamp_glow` and `upscale` too (the other levels put back the first five at their defaults). Custom when they are none of these. A level also sets tuning keys with no row, which do not count toward Custom: `scene_shadow_cascades` (Low 4, Medium 3, Max 4), `scene_shadow_band` (Medium 0, else 1), `scene_shadow_roll` and `scene_shadow_fine` (Low 0; Medium 3 / 0.008, Max 3 / 0.004; roll 0 off Metal), `scene_ao_res` 2, `scene_gi_rate` 0, `upscale_native` 0. A settings file at a level gets that level's tuning for the keys it does not name. An older Medium file (4 x 2048 maps, Low soft taps) loads as today's Medium |
| Renderer | Graphics › [Quality] Renderer | `scene` | Original 0 (the game's own draws), Deferred 2 (the scene renderer, lit per pixel); 1, per vertex, is still read from the file and shows as Deferred |
| Anti-shimmer (temporal) | | `filter` | 1 on; fixed (fx.txt's line ignored) |
| Temporal blend | | `temporal` | 0.85 |
| Sharpening | Graphics › [Quality] Sharpening | `sharpen` | 0.3 (0–1) |
| Color grading | Graphics › [Color] Color Grading | `grade` | 1.0 (0–1) |
| Saturation | Graphics › [Color] Saturation | `sat` | 1.25 (0.5–1.5) |
| Contrast | Graphics › [Color] Contrast | `contrast` | 0.4 (0–0.5) |
| PS2 accuracy: what the PC version draws wrong drawn as the PS2 does (after [portfix](https://github.com/voetre/portfix)): shine, summons' halos, disintegrate, Port Bastok's sea and the menu buttons' rims, each below | Graphics › [Quality] PS2 Accuracy | `fix_ps2` | 1 PS2; 0 all of them as the PC draws them. Each one's own setting turns it alone off (0) while this is on |
| Shine as on the PS2: sphere-mapped metal at the PS2's mapping and strength, the light's highlight on weapons and armour, and the shiny batches some weapon files lost drawn shiny again (after [portfix](https://github.com/voetre/portfix)) | (fx.txt only), with PS2 Accuracy | `fix_shine` | 1 PS2; 0 as the PC draws it (dull, half strength) |
| Disintegrate as on the PS2: effects that break a model up (the Shadow Lord's change of form, Eald'Narche's, Kam'lanaut's, Selh'teus's) take it apart into tumbling pieces with smoke and a heat haze (after [portfix](https://github.com/voetre/portfix)) | (fx.txt only), with PS2 Accuracy | `fix_disintegrate` | 1 PS2; 0 as the PC draws it (the model stays whole) |
| Summons' halos (Carbuncle's) soft, as on the PS2: drawn from the full-size silhouette, not its 256×256 copy (after [portfix](https://github.com/voetre/portfix)) | (fx.txt only), with PS2 Accuracy | `fix_summon_halos` | 1 PS2; 0 as the PC draws them (a thin stepped rim) |
| Summons' halos capped in reach: how far the halo's ghosts may sit from the model, in yalms, so a distant summon keeps its close-up outline (the PS2 doesn't cap it; portfix's `/portfix halomax`) | (fx.txt only), with the halos | `fix_halo_max` | 0 no cap, as on the PS2; portfix's `on` is 0.018 |

## 3. Lighting and shadows

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Modern effects (master) | | `fx` | 1 on; fixed (fx.txt's line ignored; `FFXI_FX=0` still turns them off) |
| Per-pixel lighting | | `light` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Bounce light | | `gi` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Ray tracing | | `rt` | 0 off; fixed (fx.txt's line ignored; `FFXI_FX_RT=1` turns it on) |
| Sun shadow darkness | | `sun` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Shadow casters | | `sun_casters` | 0 all, 1 characters, 2 world |
| Shadow edges | | `sun_soft` | 0 hard, 0.03 soft |
| Shadow detail (near map) | | `sun_detail` | 4096 (2048/4096/8192; 512–8192 in the file) |
| Indoor shadows | | `moghouse` | 0 (0–1) |
| The game's own character shadows | | `gameshadows` | 0 auto; fixed (fx.txt's line ignored) |
| Dawn/dusk long shadows | | `sun_dusk` | 1 |
| Sun shadow reach | | `sun_distance` | 100 |
| Near map reach | | `sun_near` | 10 |
| Off-screen caster prime | | `sun_prime` | 300 (0 never) |
| Sun direct strength | | `sun_direct` | 0.5 |
| Sun face / min | | `sun_face`, `sun_min` | 0 / 0 |
| Contact shadow | | `shadow`, `shadow_length`, `contact_steps` | 0 (fixed, as `light`) / 0.6 / 0 (the steps a frame, 1–16; 0 follows `ao_quality`: 8, 12, 16) |

## 4. Ambient occlusion

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Strength | | `ao` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Quality | | `ao_quality` | 1 medium (10 taps); 0 low (6), 2 high (16); the contact shadows' steps follow it (12; 8, 16) |
| Radius | | `radius` | 1.0 (0.25–3) |

## 5. Atmosphere

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Fog density | | `fog` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Fog falloff / height / max | | `fog_falloff`, `fog_height`, `fog_max` | 0.08 / 2.0 / 0.5 |
| Fog sun glow / phase | | `fog_sun`, `fog_g` | 0.5 / 0.6 |
| God rays | | `rays` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Ray decay / length | | `rays_decay`, `rays_length` | 0.965 / 0.85 |
| Bloom | | `bloom` | 0; off and fixed: the older effects are gone (fx.txt's line ignored; `FFXI_FX_<KEY>` still sets it) |
| Bloom threshold | | `threshold` | 0.75 (0.3–1) |
| Post bloom (lamps, spells, sun; with or without `FFXI_FX`, Metal and Vulkan) | Atmosphere › [Bloom] Strength | `post_bloom` | 0 off (1 tuned) |
| Post bloom sky threshold / knee / spread | | `bloom_threshold`, `bloom_knee`, `bloom_radius` | 0.95 / 0.05 / 1 |
| Post bloom emissive weight: effects and lamp glows / sun, moon, sky | | `bloom_emissive_fx`, `bloom_emissive_lights` | 1.2 / 1.5 |
| Depth of field (Metal and Vulkan) | Atmosphere › [Depth of Field] Strength | `post_dof` | 0 off (1 tuned) |
| DOF focus (0 follows the player) / sharp range / ramp / near blur | | `dof_focus`, `dof_range`, `dof_ramp`, `dof_near` | 0 / 50 / 150 / 0 (0–1) |
| Sun shafts (scene renderer with `scene_shadows`, Metal and Vulkan) | Atmosphere › [Sun Shafts] Strength | `post_shafts` | 0 off (1 tuned) |
| Shafts haze density / quality (2 a third of the scene, 16 steps; 1 a fifth, 10) / forward lobe / reach / over frames | | `shafts_density`, `shafts_q`, `shafts_g`, `shafts_dist`, `shafts_temporal` | 1 / 2 / 0.6 / 120 / 0.9 |
| Specular highlights (scene 2 with `scene_shadows`, Metal and Vulkan): strength / lamps' share / wetness / anti-aliasing width | | `scene_spec`, `scene_spec_lamps`, `scene_spec_wet`, `scene_spec_aa` | 0 off (1 tuned) / 1 / 0 (0–1) / 1 |
| HDR scene target (Metal and Vulkan): on / tonemap (0 neutral, 1 highlight shoulder, 2 ACES) / exposure / white point / knee | | `scene_hdr`, `tonemap`, `exposure`, `tone_white`, `tone_knee` | 0 / 0 / 1 / 4 / 0.8 |
| Render scale: world pixels across over window pixels | Display › Render Scale (50%, 67%, 85%, 100%, 150%) | `render_scale` | 1; 0.33 to 2. Lower is faster; the menus stay sharp. Metal: live, MetalFX with `upscale` on at 0.5 to 1, else bilinear. Windows and Linux: from the next start (the host sizes the world), at most 1 with `upscale` on. `upscale_scale` is its old name, read when the settings have it and not `render_scale`, with `upscale` on. Android, Web, Wii, Switch: none |
| Temporal AA at native size (Metal): MetalFX's temporal scaler at `render_scale` 1 too, in place of FXAA. Off, temporal runs only below 1. It cost about 3 ms over FXAA on an M1 Max. `FFXI_UP_SHADERWRITE=1` (env) makes every upscaled colour target shader-writable, as before, to compare | | `upscale_native` | 0 |
| Upscaling: off / spatial / temporal; sharpening | Graphics › [Upscaling] Upscaling, Upscale Sharpening | `upscale`, `upscale_sharpen` | 0 / 0.25; Metal with MetalFX 2. Metal: MetalFX at a `render_scale` of 0.5 to under 1 (the menu's Off / Spatial / Temporal (beta); at 100% neither runs and FXAA does); temporal (2) is the sharp one (jittered, mip-biased, anti-aliased; at 1 only with `upscale_native`), spatial (1) is grainy without anti-aliased input. Windows (Direct3D 12) and Linux (Vulkan): 1 FSR 1 (EASU, then RCAS at `upscale_sharpen`); 2 on Windows AMD's FSR SDK (FSR 4 on a Radeon RX 6000 or later, FSR 3.1 on other GPUs; its DLLs beside `host64.exe`, which `tools/build.py` fetches; FSR 1 without them), on Linux FSR 1. Android and Web: none yet |
| Lamps (scene 2, Metal and Vulkan): every lit lamp per pixel, faded at its range / reach / glow sprite and size | | `scene_lamps`, `scene_lamp_far`, `scene_lamp_glow`, `scene_lamp_glow_size` | 0 off (1: the game's strength) / 120 / 0 / 0.6 |
| Lamps: on/off fade (seconds) / fire flicker / character shadows from the nearest lamps (0-4) and cube size / shadow debug | | `scene_lamp_fade`, `scene_lamp_flicker`, `scene_lamp_shadows`, `scene_lamp_shadow_size`, `scene_lamp_debug` | 1.5 / 0.06 / 4 / 256 / 0 |
| Lamps: the zone casts in those lamps' cubes too (what the game drew that frame; drawn again when the lamps change or every 600 frames) | Shadows › [Lamps] Walls Cast | `scene_lamp_zone` | 1 on (0: characters only) |
| Low sun (scene renderer): the shadows' light never falls lower than this many degrees over the horizon, bearing kept / turned this many degrees south, so north and south walls don't stand edge-on to an east-west sun. Shadows also dip out for a few seconds as the game turns its light between sun and moon. 0: as the game has it | | `scene_shadow_low`, `scene_shadow_tilt` | 17 / 15 |
| Night (scene renderer, eased through dusk and dawn by the sun's height): the moon's shadows' strength as a share of the sun's / their penumbra's width / the sun, moon and ambient light at midnight / a cool grey shift on them; lamps untouched | | `moon_shadow`, `moon_soft`, `night_exposure`, `night_tint` | 0.7 / 1.5 / 0.6 / 0.35 |
| Sky (scene renderer): 2 the sun and moon placed from a smooth clock of our own that follows the game's (the game's light shown where they differ by over 3°), and the main light dimmed near the horizon so the swap between sun and moon is not seen; 1 turned toward the game's light, one step behind; 0 as the game has them | | `sky_chase` | 2 |
| Sky clock (debug): the clock the scene renderer reads, sped up / moved by game hours / also handed to the game's own sun and moon (so the game's light and every shadow follow it). Never changes the game's clock | | `sky_clock_scale`, `sky_clock_offset`, `sky_clock_game` | 1 / 0 / 0 |
| Sun shadow map size | Shadows › [Sun and Moon] Detail | `scene_shadow_size` | 2048 (Low 1024, Medium 1536, Normal 2048, High 4096, Ultra 8192) |
| Lamps fill the sun's and moon's shadows: gone where lamp light is at least 1/n of the sun's or moon's | Shadows › [Night] Lamp Fill | `shadow_fill` | 0.5 (0: never) |
| Soft shadows (scene renderer: sun and moon cascades, characters' layers, lamp cubes), hard at contact and softer away from the caster: how soft (0: the fixed filter) / the sun's angular size in degrees (tripled toward the horizon) / the moon's / a lamp's in units / 1 Low, 2 High taps | | `shadow_softness`, `sun_size`, `moon_size`, `lamp_size`, `shadow_soft_q` | 1 / 2 / 3 / 0.3 / 2 (0 Hard: sun and moon one compare, no softening) |
| Lighter Modern lighting (Metal): shadow cascades (1–4; fewer end shadows nearer) / occlusion size (2 half, 4 quarter) / bounce light probes traced a frame (1 in this many; 0 the quality's own, 12 or 16) | | `scene_shadow_cascades`, `scene_ao_res`, `scene_gi_rate` | 4 / 2 / 0 |
| Sun shadow cost test (Metal): 0 normal, 1 the cascade picked and nothing fetched, 2 one compare and nothing else, 3 no character layers, 4 no blend between cascades, 5 neither (3-5 with the hard filter). Built into the world and character pipelines, with the filter (hard, fixed, PCSS from `shadow_soft_q` and `shadow_softness`) | | `scene_shadow_probe` | 0 |
| Sun shadows (Metal): the world takes the characters' shadow layers (always; the environment can turn it off to compare) / cascades blend at their edges | | `scene_shadow_chars`, `scene_shadow_band` | 1 / 1 |
| Sun shadow redraws (scene renderer): 0 as the light steps, one cascade a frame; 1 the light followed every frame, one cascade a frame; 2 cascade 0 every frame and the others in turn (Metal; elsewhere 1); 3 each cascade when its light is `scene_shadow_fine` × 2^k degrees off, cascade 0 and at most one other a frame (one in all off Metal). Overall Quality sets them | | `scene_shadow_roll`, `scene_shadow_fine` | 3 on Metal, 0 elsewhere / 0.004 (Medium 0.008) |
| Modern fog (scene renderer) in place of the game's fade to grey: on / density next to the game's fog end (1: 4% of a point's light left there) / thinning with height per unit risen / lamp halos and how far above the game's light their lanterns hang / debug (1 how much it takes, 2 what it adds) | Atmosphere › [Fog] Modern Fog, Density, Ground Fog, Lamp Halos | `fog_modern`, `fog_density`, `fog_thin`, `fog_lamps`, `fog_lamp_lift`, `fog_debug` | 0 / 1 / 0.03 / 1.5 / 1.5 / 0 |
| Modern fog as one volume with the sun shafts (the shafts' march: shadowed sun, the air's own light, lamp halos, ground mist; over frames) / drifting mist's strength (a layer some 1.5 units deep over level ground, wherever it lies; thicker in fog, rain and snow, thinner and faster in wind), size (units), drift (units a second) | Atmosphere › [Fog] Volume, Drifting Mist | `fog_volume`, `fog_ground`, `fog_ground_size`, `fog_drift` | 1 / 0.5 / 8 / 0.6 |
| How much of the fog volume's sky light a sun shadow takes away (0 none, 1 all): the haze in an arch's or cliff's shadow darker than in the open, so thick fog (Qufim) doesn't lift shadows to the lit rock's level | — | `fog_shade` | 0.4 |
| Testing: the shadows' light held low ahead of the camera (degrees up, degrees turned; the draws keep the game's light); the shafts alone | | `scene_sun_test`, `scene_sun_test_turn`, `shafts_debug` | 0 / 0 / 0 |

## 6. Water

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Modern water on/off | Nature › [Water] Modern Water | `water` | 1 |
| Sky reflection | Nature › [Water] Reflection | `water_reflect` | 0.6 (0–1) |
| Sun highlight | Nature › [Water] Sun Highlight | `water_spec` | 2.0 (0–4) |
| Foam amount | Nature › [Water] Foam | `water_foam` | 0.6 (0–1) |
| Foam depth | | `water_foam_width` | 0.8 |
| Refraction | | `water_refract` | 0.015 |
| Clarity depth | | `water_clarity` | 3.0 |
| Soft edge | | `water_soft` | 0.15 |
| Ripple tilt / density | | `water_ripple`, `water_scale` | 0.25 / 0.6 |
| Port Bastok's sea keeps its tint near the camera: its ripple layer drawn after the tint, as the PS2 does (after [portfix](https://github.com/voetre/portfix)) | (fx.txt only), with Graphics › PS2 Accuracy | `fix_water_layers` | 1 PS2; 0 as the PC draws it (black close up) |

### Grass

Tufts on grassy ground around the player, on every platform but the Wii. Ground counts as grass
when its texture is mostly green. `FFXI_GRASS_LOG=1` logs each ground texture and the verdict.

| Setting | Menu | fx | Default / range |
|---|---|---|---|
| Grass on/off | Nature › [Grass] Grass | `grass` | 0 |
| Tufts per square yalm near the player | Nature › [Grass] Density | `grass_density` | 4 (1–16 menu) |
| How far it grows, in yalms | Nature › [Grass] Distance | `grass_radius` | 40 (10–100 menu) |
| Tuft height, in yalms | Nature › [Grass] Height | `grass_height` | 0.5 (0.2–1.5 menu) |
| Wind sway, as a share of the height | Nature › [Grass] Wind | `grass_wind` | 0.15 (0–0.5) |
| Tuft width / steepest ground in degrees | | `grass_width`, `grass_slope` | 0.6 / 35 |

## 7. World detail and distance

| Setting | Menu | fx | CLI | App | Default / range |
|---|---|---|---|---|---|
| World draw distance | Graphics › [World Detail] Draw Distance | `draw` | `--draw-distance k` or `WxC` | `FFXIDrawDistance` | 1 as the game; 0.5–20 CLI, 1–6 menu |
| Character draw distance | Graphics › [World Detail] Character Distance | `draw_entities` | (second half of `WxC`) | | 1–4 menu |
| Level of detail | | `lod` | `--lod near\|game` | `FFXILod` | the command line's (fx.txt's line ignored) |
| Occlusion check | | | | | off (`FFXI_PROBE=gpu`: exact) |

## 8. Interface

| Setting | Menu | CLI | App | Default / range |
|---|---|---|---|---|
| Nameplate shape | Interface › [Nameplates] Shape | `--nameplates fix\|off` | `FFXINameplates` | Fixed (4:3) / Stretched; modern.cfg `nameplates` |
| Nameplate size | Interface › [Nameplates] Size | `--nameplate-scale s\|sxXsy` | `FFXINameplateScale` | 1 (0.5–2 menu, 0.25–4 CLI); modern.cfg `nameplate_scale` |
| Hide Trust | Interface › [Menus: Content] Trust | | | Show |
| Hide Mounts | Interface › [Menus: Content] Mounts | | | Show |
| Hide Geomancy | Interface › [Menus: Content] Geomancy | | | Show |
| Hide Master Levels | Interface › [Menus: Status Pages] Master Levels | | | Show |
| Hide Unity | Interface › [Menus: Status Pages] Unity | | | Show |
| Hide Job Points | Interface › [Menus: Status Pages] Job Points | | | Show |
| Hide Alter Ego Points | Interface › [Menus: Status Pages] Alter Ego Points | | | Show |
| Menu buttons without the PC's light rim on their top and left edges, as on the PS2 (after [portfix](https://github.com/voetre/portfix)) | (fx.txt only), with Graphics › PS2 Accuracy | | fx `fix_button_rims` | 1 PS2; 0 as the PC draws them |
| High Res Glyphs | Interface › [Text] High Res Glyphs | | | On / Off; modern.cfg `hires_glyphs`, `FFXI_HIRES_GLYPHS=0` for a run. The texture pack's glyph entries: the menu title font (`menu2fon`), the small label font and the nameplate font (`font/font`) as distance fields the shader cuts sharp at any size (Metal; `<hash>_<w>x<h>_sdf.dds`, `_sdfa.dds` premultiplied, made by `tools/make_menu2fon.py --sdf` and `tools/make_font_font.py`), and an 8x title font for the other back ends (`_hr.dds`). Off: the game's own images, or the ordinary pack entries. Takes at once |
| Addon scale | Interface › [Addons] Addon Scale | | | 1 (0.5–3), apart from UI Scale; modern.cfg `addon_scale`. Addons draw, place and get the mouse in their own pixels, the back buffer's over this (Windower's UI resolution, Ashita's screen size); the overlay scales them up, ImGui's text made at that size |
| Command key (macOS, iOS) | Interface › [Keyboard] Command Key | | | Command / Ctrl; modern.cfg `cmd_ctrl`. Ctrl: Command is the game's Ctrl on its side (DirectInput and window messages), and a Ctrl bind of an addon fires with it; the overlay's own text fields keep Command. On macOS the menu bar's Command shortcuts (Hide, Close, Minimize, Settings) are off while it is on, all but Quit (Command-Q) |

### Gamepad

The game's own button map, registry `padsin000`, which on Windows only `FFXiPadConfig.exe` sets. The
Gamepad buttons in the title screen's Config window and in Config (item 13) open **Config › Gamepad**
in its place. It is also in the Advanced list.

- Each row is a function, set to a button (None, A, B, X, Y, LB, RB, LT, RT, L Stick, R Stick,
  Start, Back, the D-pad).
- A button given to one function is taken from the function that had it, which is left with none.
- A change is written at once and the game reads the map again (window message `0x800b`), so it
  applies without a restart.
- Button names are an Xbox pad's. SDL lays every pad out as one (A is the bottom face button).

| Rows | Default |
|---|---|
| [Buttons] Select / Confirm, Cancel, Active Window, Main Menu, Autorun, Macro Palette (Ctrl), Macro Palette (Alt), Heal / Lock Target, Change View, Target Nearby NPC, Map, Hide Menus, Logout, Soft Keyboard (not on iOS) | A, B, Y, X, LB, LT, RT, L Stick, R Stick, none, none, Back, Start, RB |
| [Sticks] Left Stick Across, Left Stick Up / Down, Right Stick Across, Right Stick Up / Down | what SDL reads them as |
| [Menu Directions] Up, Down, Left, Right | the D-pad |

Select (a click, Enter, or the pad's confirm) on a row to make it listen. Its box says what to do,
and the next button pressed on the controller (a trigger too) is that function's. Escape cancels;
Backspace or Delete clears the row to None. The game ignores the controller while a row listens.
Left and right still step through the list.

Sticks is not the game's map but the controller's own: which of its axes each stick axis is
(`host/padmap.c`). It is for a controller SDL reads wrong (a handheld's built-in sticks).

- Select a row and push that stick right or down. Pushed the other way, the axis is saved reversed.
  Or step through Axis 0-7 and each reversed with left and right.
- It is an SDL gamepad mapping for that controller (its GUID). It applies at once and is kept in
  `gamepads.txt` in the data folder, which is read at the next start.

The page scrolls when it is taller than the interface (as Config › Addons does): up from its top row
or down from its bottom one, or the mouse wheel.

What the game's sticks do (movement and camera) and the button combinations (`padexsin000`) are not
on the page.

**The 2009 client** has no Config › Advanced (its menu addresses aren't found), so **F12** opens the
same rows in an overlay window instead (`host/addons/gui.cpp` `xi_gui_gamepad`, `host/modern.c`).

- Pick a button from each row's list, or Record and press it on the controller. Clear sets None.
- F12 or Escape closes it (Escape first cancels a recording).
- Its window has no `0x800b` message, so a change is applied by running the game's own pad-settings
  reader again (`recomp/meta/builds.json` `pad_config`, `pad_reload`).
- That client reads the pad only through DirectInput, where a `padsin000` value is a DirectInput
  button. host64's DirectInput pad numbers its 16 buttons as the XInput codes above (`dinput_pad`,
  `runtime/portable/winapi/dinput.c`), so ffxi.reg's map and this window's mean the same buttons as
  on today's clients.

## 9. Textures & game data

| Setting | CLI | App / Env | Notes |
|---|---|---|---|
| Texture packs | `--textures <dir>` (×8) | `FFXI_BUNDLED_TEXTURES` | default `<data dir>/textures`, then bundled `assets/textures` (font, slot bar) |
| Vector status icons | | `FFXI_VECTOR_ICONS=0` turns them off | on: every buff and debuff icon redrawn from vector art of our own (templates for the designs many effects share, one-off art in `host/vicons_art_*.inc` for the rest) at 128×128 with mipmaps, so they stay sharp at any UI scale (`host/ui/vicons.c`). A texture pack's entry for the same icon wins |
| DAT overlays (XIPivot-style) | `--dats <dir>` (×8) | `FFXIDats` | first folder wins |
| Custom server items | `--cexi off\|items\|full` | `FFXICexi` | CatsEyeXI-style ids |

## 10. Addons

| Setting | Where | Notes |
|---|---|---|
| Per-addon on/off | Advanced › Addons, `addons.cfg` | Ashita, Windower, xi |
| Addons master switch | `FFXI_ADDONS` env | |
| Slow-call log threshold | `FFXI_ADDON_SLOW` env (ms), `/addon prof slow <ms>` | default 100; 0 off |
| Addon test harness | `--addon-harness` | dev |

## 11. Server & sign-in

| Setting | CLI | App / Env |
|---|---|---|
| Server / lobby host | `--server` (`--lobby` old name) | `FFXIServer` |
| Launcher session | `--session`, `--auth`; `--pol-status stdio` | |
| LandSandBoat sign-in | `--user`, `--pass`, `--otp`, `--login-token` | `FFXI_PASSWORD`, `FFXI_LSB_SESSION` |
| Ports | `--authport` 54231, `--dataport` 54230, `--viewport` 54001 | |
| Trust server cert | `--trust on\|off` | |
| Loader version | `--loader-version a.b.c` | |

## 12. Integrations

| Setting | Where |
|---|---|
| Discord presence | `FFXI_DISCORD`, `FFXI_DISCORD_APP_ID`, `FFXI_DISCORD_NAME`, `FFXI_DISCORD_SERVER`, `FFXI_DISCORD_START` |
| In-process control (MCP) | `FFXI_CONTROL=1` |
| Config rows from a test | `/menu set <key> <value>` sets the first row with that key as the menu does (`@quality`, `@renderer` too) and saves. `/menu dump` logs every row: `menu: <header> > <label> = <shown choice> (<key>=<value>)` |

## 13. Install & paths

| Setting | CLI | App / Env |
|---|---|---|
| Game folder | `--game` | `FFXIGameFolder` |
| Host data folder | `--data-dir` | |
| USER folder (settings, macros) | `--user-dir` | |
| Cache folder | | `FFXI_CACHE_DIR` |
| fx settings file | | `FFXI_FX_FILE` (default `fx.txt` in cache) |
| Registry files | `--reg`, `--reg-overlay`, `--reg-final` | |

## 14. Developer & diagnostics

Not for players.

| Area | Switches |
|---|---|
| Effects | `debug` (fx), `FFXI_FX_DEBUG`. `FFXI_FX_DEBUG=upin` (Metal): the upscaler's input with any non-finite or negative pixel in magenta |
| Upscaler tests (Metal) | `FFXI_UP_SANITIZE=1`: the upscaler's input clamped to finite, 0-65000. `FFXI_UP_JITTER_TEST=1`: a one-pixel checker drawn over the world before the upscaler; `FFXI_UP_JSIGN=<x>,<y>` (±1 each) sets the jitter's sign for that test only. History resets are logged with the reason. With pass timing, `gpu up wait` holds the GPU's wait for the upscaler. Near 0 on Apple GPUs; the wait falls before the pass starts |
| Rendering | `FFXI_DRAWLOG`, `FFXI_TEXLOG`, `FFXI_TEXDUMP`, `FFXI_PROBE`, `FFXI_PROBE_DRAW`, `FFXI_FADE_SCISSOR`, `FFXI_ASYNC_READBACK`, `FFXI_UI_NATIVE`, `FFXI_FPS` |
| GPU validation | `FFXI_VK_VALIDATION`, `FFXI_D3D12_DEBUG` |
| World | `FFXI_LODLOG`, `FFXI_WATERLOG`, `FFXI_PRIMELOG` |
| Files / net | `FFXI_DATS_TRACE`, `FFXI_NET_TRACE` |
| Recompiler | `FFXI_RECOMP_TRACE`, `FFXI_RECOMP_MISSING` |
| Profiling | `FFXI_PROFILE`, `FFXI_SAMPLE`, `FFXI_GPU_TIMES` |
| Frame trace | `/frametrace [seconds] [gpu]`, `FFXI_FRAMETRACE=<seconds>`, `FFXI_FRAMETRACE_GPU=1`. One CSV row a frame: the frame's parts, the CPU's time by part (`cpu_*_ms`, adding up to the frame), counters, and the GPU's time (`gpu_ms`; by pass with `gpu`, and the sun's zone layer by cascade in `sh_ms0`-`sh_ms3`; on Metal its vertex stage, the gap before its pixels start, and its pixels in `gpu_shadow_verts_ms`, `gpu_shadow_gap_ms` and `gpu_shadow_pixels_ms`). `amb_step`: the largest change of an ambient or sun colour channel since the last frame, 0-1. `ao_ran`: scene AO was made this frame; `ao_bound`: the zone's draw used it (1 or 0, empty when not drawn). A summary goes to the log and `frametrace-<time>-summary.txt`. Report: `tools/debug/frametrace_report.py` (`--compare` for two runs) |
| Bench in a covered window (Metal, macOS) | `FFXI_BENCH_OFFSCREEN=1`: while the window is fully covered, the last pass draws into a texture, not the window, so a covered window's slow `nextDrawable` does not count. One frame a second is still shown. While any of the window shows, frames present as usual. The window is checked four times a second; the log says `bench: window covered, drawing offscreen` or `bench: window visible` at each change. The trace's `presented` column is 1 on frames that asked for a window image. Off by default |
| Bounce light tests (Metal) | `FFXI_GI_CPU_CLEAR`, `FFXI_GI_NO_NEW_FIRST`, `FFXI_GI_FIXED_HYST`, `FFXI_GI_NO_FAST_BLEND`, `FFXI_GI_NO_GAP_WARM`: each set to 1 turns one pop-in fix off (the zone's probes cleared on the GPU; new probes traced first; hysteresis by the trace rate; the fast blend for big changes; the warm start after 30 frames off) |
| Frame dump (Metal, macOS) | `FFXI_FRAME_DUMP=<dir>,<n>[,trace]`: every nth frame to `<dir>/f<serial>-t<ms>.png`, listed in `<dir>/index.csv`. `serial` matches the frame trace's `serial` column. `trace`: only while a frame trace runs. Four writers; when they fall 12 frames behind, the oldest is dropped. The trace's last line counts frames written and dropped |
| Renderer layers | `layers` (fx), `FFXI_FX_LAYERS`: 0 as set (default); 1 Core only; 2 Core and Modern lighting. Core is the game's look, its own draws or the scene renderer's (`scene`), with its lighting and fog in the shaders. Modern lighting is `scene_shadows`, `scene_gi` and `scene_ao`, kept as set at 2 and off at 1 (the game's own character shadows back on). Both turn off `fx`, `sharpen`, `grade`, `aa`, `water`, `grass`, `post_bloom`, `post_dof`, `post_shafts`, `fog_modern`, `fog_volume`, `scene_hdr`, `tonemap`, `scene_spec`, the lamps (`scene_lamps`, `scene_lamp_glow`, `scene_lamp_shadows`) and `upscale`. A key set in the environment keeps its value, so `FFXI_FX_LAYERS=1 FFXI_FX_SCENE_GI=1` is Core and bounce light alone |

---

## Not in a menu yet

- The tuning keys above with no Menu entry (fog, rays, sun shadows, water): only `fx.txt` reaches
  them. The plan is a tuning page linked from each group.
- **Three draw-distance ranges**: CLI 0.5–20, menu 1–6 (world) / 1–4 (characters).
- **`--aspect auto|off|<w:h>`**: the 3D scene's aspect ratio. `auto` (the default) follows the
  window's shape; `off` leaves the game's own; `4:3` or `1.333` sets one. Command line only.
- **Music and sound effects volume**: modern.cfg `music_volume`, `effects_volume` (0–100),
  set by the launcher. When set, they override every character's own Sound sliders. Moving a
  slider in game writes the new value back. Unset keeps each character's own.

## Menu tree

```
Config
└── Advanced
    ├── Display
    │   ├── [Window] ........ Window Mode, Resolution
    │   ├── [Scaling] ....... UI Scale, Interface Shape, Background Resolution
    │   └── [Performance] ... Frame Rate, FPS Counter
    ├── Graphics
    │   ├── [Quality] ....... Overall Quality, Renderer, Anti-Aliasing, Texture Filtering, Sharpening
    │   ├── [Upscaling] ..... Upscaling, Render Scale, Upscale Sharpening
    │   ├── [Color] ......... High Dynamic Range, Tone Mapping, Exposure, Color Grading, Saturation,
    │   │                     Contrast
    │   ├── [PS2 Accuracy] .. Summon Halos, Shine, Disintegrate
    │   └── [World Detail] .. Draw Distance, Character Distance
    ├── Shadows
    │   ├── [Sun and Moon] .. Shadows, Softness, Sun Size, Soft Quality, Detail
    │   ├── [Night] ......... Moon Shadows, Lamp Fill
    │   └── [Lamps] ......... Lamp Shadows, Walls Cast
    ├── Lighting
    │   ├── [Lamps] ......... Lamp Light
    │   ├── [Night] ......... Night Brightness, Night Tint
    │   ├── [Bounce Light] .. Strength, Quality
    │   ├── [Ambient Occlusion] Strength, Quality, Radius
    │   └── [Highlights] .... Strength, Wetness
    ├── Atmosphere
    │   ├── [Fog] ........... Modern Fog, Density, Ground Fog, Lamp Halos, Volume, Drifting Mist
    │   ├── [Sun Shafts] .... Strength, Quality
    │   ├── [Bloom] ......... Strength, Effect Glow, Lamp Glow
    │   └── [Depth of Field]  Strength, Sharp Distance
    ├── Water
    │   └── [Water] ......... Modern Water, Reflection, Sun Highlight, Foam, Surface Lift, Layer Order
    ├── Interface
    │   ├── [Nameplates] .... Shape, Size
    │   ├── [Menus: Content]  Trust, Mounts, Geomancy
    │   ├── [Menus: Status Pages] Master Levels, Unity, Job Points, Alter Ego Points
    │   ├── [Menus: Buttons]  Button Edges
    │   ├── [Text] .......... High Res Glyphs
    │   ├── [Addons] ........ Addon Scale
    │   └── [Keyboard] ...... Command Key (macOS, iOS)
    ├── Gamepad (also the game's Gamepad buttons)
    │   ├── [Buttons] ....... Select / Confirm, Cancel, Active Window, Main Menu, Autorun,
    │   │                     Macro Palette (Ctrl), Macro Palette (Alt), Heal / Lock Target,
    │   │                     Change View, Target Nearby NPC, Map, Hide Menus, Logout, Soft Keyboard
    │   └── [Menu Directions] Up, Down, Left, Right
    └── Addons .............. one row an installed addon (xi, Ashita, Windower)
```

Set before the game starts, so not in the game's menus: server and sign-in, game data (texture
packs, DAT overlays, `--cexi`), integrations (Discord) and paths (sections 9, 11, 12 and 13), and
the developer switches (section 14).

## Features by client build

`recomp/meta/features.json` is the list; `tools/buildinfo.py` (`features()`) resolves it for the build
`tools/prepare.py` chose, and `tools/build.py` writes the result to `generated/build.h` as
`FFXI_FEATURE_<ID>` (1 or 0) and `FFXI_FEATURE_TABLE`. A feature's rules, all of which must hold:

| key | meaning |
| --- | --- |
| `min_build`, `max_build` | the first or last build label (the PE timestamp date `recomp/meta/builds.json` is keyed by) it works on |
| `builds` | only these build labels |
| `needs` | keys the build's `recomp/meta/builds.json` entry must have: `hooks.lod_pick`, `patches.frame60`, `addresses.scene_mgr`, or `modern` (every Config › Modern address) |

A build's entry in `recomp/meta/builds.json` may override the result: `"features": {"<id>": true}` turns it
on (tested on that build), `{"<id>": "<why>"}` turns it off with that reason. To gate a new
addition, add it to `recomp/meta/features.json` and test `FFXI_FEATURE_<ID>` where it switches on; the
launcher reads `features` from `runtime.json` (or `host64 --features`) to show it as unavailable
rather than offer it.

The clients from 2009 and 2010 have these of host64's additions:

- the widescreen view (`aspect`);
- 60 fps in the world (`frame60`: a translated variant of their frame loop, as they have no frame
  divisor);
- draw distance and nameplates;
- the modern effects' post-processing (`modern_fx`);
- PS2 Accuracy's fixes to the game's draws (`ps2_draws`, not tried on them);
- the 2009 one only: `dinput_pad` (the gamepad's buttons in XInput's numbering, and Config ›
  Gamepad's rows on F12).

The rest need hooks those builds don't have. They have no addons (`addons`): Ashita's and
Windower's libraries read today's packets, resources and memory, and get them wrong on those
clients (battlemod read the 2009 client's action packets with today's field widths and named Gust
Slash "Viruna"). The addon host still runs for host64's own parts (the control port, the 60 fps
login check), but no addon or startup script (`boot`, `default`, `init`) is loaded.

