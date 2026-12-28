# Medal of Honor: Allied Assault VR

An unofficial mod that lets you play **Medal of Honor: Allied Assault (2002, PC)** in virtual reality. The game
runs as it is: an `opengl32.dll` placed next to `MOHAA.exe` translates its OpenGL rendering to Direct3D 9 and draws
every frame in true stereoscopic 3D for the headset. Look wherever you like, aim and shoot with your hand, hold
rifles with both hands, throw grenades with your arm, steer mounted guns with your hands, look through the sniper
scope and the binoculars, walk around your room. Missions, enemies, damage and rules are the original game's.

**Version 0.8.5.2**: the whole single-player campaign can be played from start to finish, but some things are still
rough. Feedback is welcome in the [Issues](../../issues).

### What's new in 0.8.5.2

- **Sniper scope like the gas mask** (VR option *Sniper scope image*): *left eye lens* or *right eye lens*. When you
  bring the eyepiece close to that eye, the eye sees only a round lens fixed to the headset, with the magnified
  scope image and the reticle inside and black around it, like the gas mask; the other eye keeps the normal view.
  *On the rifle* is the image on the scope glass, as before. In `pcvr.ini`: `[mohaa] scope_view`,
  `scope_lens_fov` (lens radius, degrees), `scope_lens_cm` (how close the eyepiece must be).
- **Scope image calibration**: with a scoped rifle the calibration session has three more items, to move, tilt and
  resize the scope image for weapon packs whose scope is not where the original one is.
- The calibration session now starts with the M1 Garand in your hand: with no weapon the game draws no arms and
  hands, and it was hard to see where your controller was in the weapon polygon.

### What's new in 0.8.5.1

- **Kar98**: after picking up the scoped Kar98, the plain Kar98 was taken for the sniper rifle (the two share a
  texture). It showed the scope and the scope's anti-shake filter, so it jittered and seemed not to keep its
  calibration. Recalibrate the plain Kar98 if you calibrated it while this happened.
- **Roll calibration** (both stick clicks together) no longer works on mounted guns and vehicles: there it measured
  the mounted gun and tilted every weapon (`[mohaa] grip_roll`). If your weapons are tilted after using a mounted
  gun, put your old `grip_roll` back in `pcvr.ini` (or 0).

### What's new in 0.8.5

- **Weapon calibration session**: run **`Calibrate weapons in VR.bat`**. The mod loads the training map, gives you
  every weapon, opens all the shooting ranges and puts you at the pistol range, facing the targets. There you can
  move and turn the weapon in your hand and move and tilt the laser, weapon by weapon, and check the result on the
  targets straight away. See [Weapon calibration](#weapon-calibration) below.
- Calibrations are stored per weapon **model** (the model file in your hand plus its shape), so they follow the
  weapons you actually have: weapon mods get their own calibration and never take the one of the original weapon.
- Safer reading of the game's memory: some unusual items could make the mod read invalid memory.

### What's new in 0.8.4

- **Arms that follow your hands**: the game's own arms now reach your controllers. Shoulders stay on your body,
  elbows bend, and each hand turns with its controller. VR option *Arms*: *follow your hands* (default) or *fixed to
  the weapon* (as before, `[mohaa] arm_ik = 0`). The free left hand always keeps the same relaxed pose, whatever
  the weapon. With a rifle or SMG held in both hands, the left hand grips the barrel where your left controller is.
- **Grenades held in your fist**: before, the game held them palm up below the controller. Now the grenade sits in
  your hand, on the palm of your real hand (the controller's grip pose), and the stick grenade is held by its
  handle.
- **With the 2x Remaster texture pack** the hands and sleeves use the game's original textures (`[mohaa]
  arms_orig_tex = 1`; 0 = the pack's), and the left hand no longer slips off the grip of the pack's weapons.
- **VR options open with a long press of the left stick click** (no grip needed any more). Rows are chosen with the
  stick only (pointing with the hand no longer changes the row). *Crosshair* is now laser / dot / none.
- **Shots go where the laser points** also when you stand in some trigger areas of the maps (in Escape from
  Trondheim the bullet came from the eyes and missed the laser dot).
- **Sniper scope in fog**: the image in the scope is no longer wrong or black on foggy maps.
- The left hand should no longer tremble when the weapon moves (walking, turning), and the arms no longer fly off on the
  truck ride of The Command Post.

### What's new in 0.8.3

- **Weapon no longer upside down or tilted with a high Model detail** (thanks for the report in the Issues): with
  Model detail on *Higher* or *Highest* the game draws more detailed arms, and the mod could take them for the
  weapon, so the weapon was drawn tilted by about 55° (the pistol hung down like a rifle). Now the mod asks the game
  which model it is drawing instead of counting its vertices, at every detail setting.
- **Walking with the weapon pointed down** no longer stops the soldier or makes him walk backward.
- Slightly less CPU time per frame (faster vertex conversion in QindieGL).

### What's new in 0.8.2

- **Left-handed mode, separate options**: *Weapon hand: left* now swaps only the weapon (triggers, grips, vibration,
  mirrored weapon and arms). The sticks stay as for right-handed players (left stick walks, right stick turns) and so
  do the A/B/X/Y buttons, unless you choose otherwise in the VR options: *Left-handed: sticks* (`[vr]
  left_handed_swap_sticks = 1`) and *Left-handed: A/B/X/Y buttons* (`[vr] left_handed_swap_buttons = 1`).
- **Weapons lined up with the laser**: since 0.8.1 the laser points 20° lower, but the weapon models were not turned
  with it; several weapons (Walther P38, BAR, Bazooka, Kar98, Springfield, Thompson...) drew their barrel up to a few
  degrees off the laser. Now every barrel lies on the laser.

### What's new in 0.8.1

- **No more VR freeze or crash after changing video settings** in the game menu (the game restarts its renderer:
  the VR session is now kept).
- **Weapons recognised with any detail setting**: with some model detail values (`r_lodscale`,
  `r_lodviewmodelcap`) the game draws different models and the mod did not recognise the weapon (sniper scope with
  no image, wrong barrel position).
- **Left-handed mode**: VR options, *Weapon hand: left* (or `[vr] left_handed = 1`). The weapon goes in the left
  hand, mirrored; the binoculars go in the right hand.
- **Weapons aim 20° lower** relative to the controller, which feels more natural with most controllers (as in other
  VR mods). To go back to 0.8: `[mohaa] weapon_pitch_down = 0`.

> A fan project, not affiliated with or endorsed by Electronic Arts. "Medal of Honor" is a trademark of its
> respective owners. This repository does **not** contain the game or any part of it.

☕ **Enjoying this mod?** If you'd like to say thanks, you can buy me a coffee on [Ko-fi](https://ko-fi.com/migcar69). Every coffee keeps the next game coming to VR. Thank you!

## Requirements

- **Your own copy of the game**: Medal of Honor: Allied Assault **War Chest** from **GOG** (`MOHAA.exe`). Only the original single-player game (Allied Assault) is supported, not Spearhead or
  Breakthrough. The mod checks the game's code before touching it: with a different `MOHAA.exe` the VR functions
  switch off and `pcvr.log` says so. No modified exe, no crack: everything happens in memory while the game runs.
- Windows 10/11, a DirectX 9/11 graphics card.
- A PC VR headset with two motion controllers and an **OpenXR runtime** (SteamVR). Tested with **PS VR2** (Sense
  controllers, through SteamVR).

## Installation

1. Download the zip from the [Releases](../../releases) page.
2. Extract it **into the game folder**, next to `MOHAA.exe` (for the GOG version, usually
   `C:\GOG Games\Medal of Honor - Allied Assault War Chest`). Make a copy of the folder first if you want to keep
   a clean installation.
3. Start SteamVR, turn on the headset and both controllers, then run **`Play in VR.bat`**.

`Play on PC.bat` starts the same game on the monitor, without VR. `Calibrate weapons in VR.bat` starts the weapon
calibration session (see below). To remove the mod, delete `opengl32.dll` from the
game folder. Settings are in `pcvr.ini` (its comments are in Italian; the main options are listed below); the log
is `pcvr.log`.

## Optional: the "MoHAA Complete 2x Remaster v2" texture pack

The mod works with the **MoHAA Complete 2x Remaster v2** texture pack (textures at twice the resolution, by its own
author; not included here: download it from its page). It looks much better in the headset. Install it like this:

1. From the pack's archive copy **only** `main\zzzz_2xp1.pk3` into the `main` folder of the game (next to
   `Pak0.pk3`...).
2. **Do not copy `zzzz_permanentcorpsesv1.pk3`** (the "permanent corpses" file in the same folder). It changes the
   game's death scripts and it made the game **crash** during play. If you already installed the whole pack, delete
   `main\zzzz_permanentcorpsesv1.pk3`.
3. The `mainta` and `maintt` folders of the pack are for Spearhead and Breakthrough: not needed for Allied Assault.
4. The pk3 must be in `main`: as a separate mod folder (`fs_game`) the game does not load its textures.

With the pack, levels take longer to load and the game uses more memory (about twice as much for textures); in our
tests the frame rate was the same. To remove it, delete `main\zzzz_2xp1.pk3`.

## Controls

| Controller | Action |
|---|---|
| Head | look anywhere; the head does not move your aim |
| Right hand | holds the weapon: the shot goes where the barrel points (laser and red dot) |
| Right trigger | fire |
| Left trigger | secondary attack (rifle butt, pistol whip...) |
| Left grip on the barrel | hold rifles and submachine guns with both hands (with one hand only the barrel sinks: see VR options) |
| Right grip | use (doors, objects); with the right hand stretched out on a door: use towards the hand |
| Grenades | hold the trigger, make the throwing gesture with your arm and release the trigger: the grenade leaves your hand at your hand's speed |
| Pistol | a sharp swing of the right hand hits with the pistol butt |
| Sniper rifle | bring the scope to your eye: inside it the scene is magnified, the red dot is where the shot lands |
| Binoculars | in your free hand (the left one, or the right one in left-handed mode); either trigger uses them, each eyepiece has its own image |
| Mounted guns | two yellow cubes appear by the handles: put your hands in them and squeeze both grips to take the gun; steer it with your hands, open both hands to let go |
| Tank | right hand: turret and cannon; left stick: drive and turn the tank. The controller buzzes when the cannon has reloaded |
| Left stick | walk and strafe towards where you look (pushed a little: walk, quietly; fully: run) |
| Left stick click | short: game menu (ESC); held: VR options |
| Right stick left / right | snap turn 30° (in the VR options: 45°, smooth or none) |
| Right stick up (held) | quick weapon selection: a polygon with your weapons appears in front of your hand; put your hand on one and release the stick |
| Right stick down | previous weapon |
| Right stick click | short: quick save; held: recentre the view |
| A / B | jump / crouch (held) |
| X / Y | reload / objectives (held) |
| Menu (left) | game menu |
| Walking around the room | your soldier follows you, with the game's collisions |

With the **left grip held**, other buttons do something else: left trigger / right grip = lean left / right, X =
holster, Y or Menu = load the quick save, A = grenade, B = pistol, right stick up / down / left / right = rifle /
submachine gun / machine gun / heavy weapon, left stick click = last weapon used.

Menus, briefings and cutscenes appear on a virtual screen in front of you: the right controller is the mouse
pointer, the right trigger clicks, A = Enter, B or Menu = ESC.

## VR options

Hold the left stick click. Stick up / down: choose a row; A, trigger or stick left / right: change it; B: close.
Changes are saved in `pcvr.ini`.

| Option | Choices |
|---|---|
| Weapon hand | right / left (left-handed mode: weapon, triggers, grips and vibration mirrored) |
| Left-handed: sticks | move left, turn right / swapped |
| Left-handed: A/B/X/Y buttons | not swapped / swapped |
| Right stick turning | snap 30° / snap 45° / smooth / off |
| Crosshair | laser / dot / none |
| HUD (health, ammo, compass) | panel in front / on the left hand / on the right hand |
| Headset brightness (gamma) | 1.0 ... 1.8 |
| Left stick moves towards | head / left hand / weapon |
| Room-scale walking | on / off |
| Rifles and SMGs | **2 hands**: with one hand only the barrel sinks; **1/2 hands**: they stay level with one hand too |
| Arms | follow your hands / fixed to the weapon |
| Reload | automatic (an empty magazine reloads by itself) / manual (only with X) |
| Throw grenades with your arm | on / off |
| Mounted guns with your hands | on / off |
| Jeep .30 cal turns with | headset / left stick |
| Comfort vignette | off / light / full |

Some other settings in `pcvr.ini`: `[vr] hud_distance`, `hud_width`, `hud_down` (HUD panel, metres),
`[vr] screen_distance`, `screen_width` (virtual screen), `[mohaa] weapon_scale`, `[mohaa] melee_swing` (hand speed in
m/s for the pistol whip, 0 = off), `[mohaa] gasmask_fov` (size of the gas mask lenses), `[mohaa] aim_deadzone`
(degrees of hand tremor ignored while aiming, 0 = off), `[mohaa] weapon_pitch_down` (how many degrees the weapons
point down from the controller, default 20), `[comandi] run_threshold` (how far the stick must go to run).

## Weapon calibration

Run `Calibrate weapons in VR.bat` (it needs the `main\pcvr\calib.scr` file of the zip, extracted into the game
folder). You start with the M1 Garand in your hand. A panel above your left hand shows the weapon you are holding
and six items (nine with a scoped rifle):

| Item | Right stick left / right | Right stick up / down |
|---|---|---|
| Weapon position | side | height |
| Weapon position | roll | forward / back |
| Weapon angle | horizontal | vertical |
| Laser start | side | height |
| Laser start | - | forward / back |
| Laser angle | horizontal | vertical |
| Scope image (scoped rifles only) | side | height |
| Scope image (scoped rifles only) | size | forward / back |
| Scope image angle (scoped rifles only) | horizontal | vertical |

- **A / B**: next / previous item. **Right stick**: adjust (gently for small steps). **Right stick click**: reset the
  item.
- **X held**: the weapon polygon with all your weapons; move your hand onto one and release X to take it.
- **Y**: hide / show the panel. Left grip + Y does nothing here (it would load the quick save).
- Values are saved in `pcvr.ini` (`[mohaa] wadj_<weapon>`, `ladj_<weapon>`, `sadj_<weapon>`) when you release the stick, and they
  apply everywhere in the game. With `[mohaa] calib_save = 0` nothing is written (try only).
- Each time you start the session, the current calibration lines are copied to
  `calibrazioni_backup\calibrazione_<date>_<time>.txt` next to `pcvr.ini`: copy them back into `[mohaa]` to undo.
- The session turns cheats on to load the map (`spdevmap training`), and the game makes its usual automatic save of
  the training map in your save folder.

## Known limits of version 0.8.5.2

- Only tested with PS VR2 through SteamVR.
- In left-handed mode the game's arm model is mirrored too, and the arms stay fixed to the weapon (they do not
  follow your hands).
- The game runs in a window on the desktop, which also shows the 3D world (handy for recording videos).
- Air bubbles in the water of Omaha Beach look out of place in VR (more with the 2x Remaster pack than without).

## Building from source

You need Visual Studio 2022 (C++) and CMake 3.20 or later. The game is 32-bit, so the dll is too:

```
cmake -S . -B build -A Win32
cmake --build build --config Release
```

The result is `build/bin/opengl32.dll` (with `openxr_loader.dll`). `tools/make_release.ps1 -Version x.y` builds it
and packs the release zip in `dist/`.

## Credits and license

The code of this project is released under the [MIT license](LICENSE). The `opengl32.dll` also contains
[QindieGL](https://github.com/crystice-softworks/QindieGL) by crystice-softworks (GPLv3,
`third_party/QindieGL/LICENSE`; our changes are marked `PCVR:` and listed in `third_party/QindieGL/PCVR_PATCH.md`),
so the dll is distributed under the GPLv3 and its complete source is this repository. The OpenXR loader
(`openxr_loader.dll`) and headers are by the Khronos Group, Apache 2.0 license (`third_party/openxr/LICENSE`).
The game belongs to its owners: do not share its files.
