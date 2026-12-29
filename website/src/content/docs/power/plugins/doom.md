---
title: Does it run Doom?
description: Yes. E1M1 on 296 by 128 black and white pixels.
sidebar:
  order: 99
---

Yes.

![The first level of Doom on the e-paper of a CDC Badge](../../../../assets/doom.gif)

This is a recording of a real badge at its real speed: a new frame about every 0.7 seconds, dithered to
the 296x128 pixels of the e-paper. The game itself is a WebAssembly [plugin](/power/plugins/) in the same
sandbox as every other one. The keypad moves (<kbd>2</kbd>, <kbd>4</kbd>, <kbd>6</kbd>, <kbd>8</kbd>), <kbd>5</kbd>
fires and <kbd>Y</kbd> opens doors. There is no sound, and as far as we know nobody has finished the level yet.

## Where is the download?

There is none. The engine is free software (GPL), but the levels, textures and monsters in the shareware
data file belong to id Software. A finished module contains them, so it is not in the plugin shop, and its
code is not published here.

You are welcome to try it yourself:

- Port the engine, for example [doomgeneric](https://github.com/ozkl/doomgeneric), with the
  [plugin SDK](/dev/plugin-sdk/). It needs a function that draws a frame and one that reads keys.
- Bring your own data file. [Squashware Doom](https://github.com/fragglet/squashware) shrinks the
  shareware version to its first level, which helps on the badge's 6 MB file system.
- Ask for 3 MB of plugin memory in the manifest right away, and leave the badge a short pause between two frames.
