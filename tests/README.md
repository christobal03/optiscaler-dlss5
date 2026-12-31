# Tests

`unit/` -- what can be tried on its own: small programs, one per file, built with any C++20 compiler. `./unit/run.sh`

`stress/` -- a small game that asks for DLSS as a game does, OptiScaler between it and a stand-in for NVIDIA's files. No NVIDIA
card is needed: on Windows it runs on WARP, Microsoft's DirectX 12 on the processor, with Microsoft's own check of every call.

* `game.cpp`, `game11.cpp`: the DirectX 12 and DirectX 11 games; what they do is given on the command line (top of the files).
* `fake_core.cpp`: `_nvngx.dll`. `fake_model.cpp`: the model; its answer is the picture it was given, and it writes down whatever
  is wrong in what it is handed.
* `cases.txt`: one line per run -- name, frames, what happens and when, settings, environment. `run.ps1` runs them all and
  fails if one of them crashes, hangs, or if the debug layer or the model has something to say.

What this cannot show: NVIDIA's own model and driver, the speed, and how a picture looks. That takes a real card.
