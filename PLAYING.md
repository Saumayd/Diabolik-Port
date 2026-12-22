# Playing Diabolik Port

Run **Play Diabolik Port.cmd** from the root of a prepared local project. The launcher looks for the existing Limited V executable in `build/targets/limited_v`, the local game installation under `gamefile/app/PCSG00272`, and MSYS2 runtime libraries in `C:\msys64\ucrt64\bin`.

## Start a new game

1. At **PRESS START**, press **C**. Select **Start** with **C** again.
2. At **NAME ENTRY**, press **Space** to keep the default name. **No** is highlighted initially. Press **Left**, then **C** to accept **Yes**.
3. Press **C** to advance dialogue. **X** opens the backlog.

**Escape confirms and Enter cancels.** Use C and V if that’s easier to remember.

## English name entry

The English controls require a matching English-script Limited V installation. The host edits data in memory and leaves the game archive untouched. Some graphics and prompts remain in Japanese.

**Direct typing** is available when the prepared build includes the main-grid input hook and the Tab hint is visible. Press **Tab**, type up to five letters or digits per field and use **Tab** or the arrow keys to change fields. **Backspace** erases, **Enter** applies and **Escape** cancels. A blank field keeps its previous value. Press **Space**, then **Left** and **C** to confirm in the game.

**On the character grid**, use **Q** and **E** to change fields. Choose a letter with the arrows and press **C**. Press **C** again for the first variant or **Right**, then **C** for the second. **V** backs out or erases a character. Each custom field has five cells. Press **Space**, then **Left** and **C** to accept.

## Controls

| Action | Keyboard or mouse | SDL gamepad |
| --- | --- | --- |
| Confirm or advance | C, Escape, left click | A |
| Cancel or go back | V, Enter, right click | B |
| Navigate | Arrows, wheel for up and down | D-pad or left stick |
| System menu or Start | Space | Start |
| Backlog | X | X |
| Shoulder buttons | Q, E | Left, right shoulder |

Clicks act on the highlighted choice. Use the wheel or arrows to change it first. Controller labels follow the SDL A/B/X/Y layout.

| Shortcut | Action |
| --- | --- |
| F1 | Open or close the controls overlay |
| F3 | Show the guest frame submission rate |
| F8 | Mute or unmute game audio |
| F9 and F10 | Lower or raise game volume in five-point steps |
| F11 | Toggle desktop fullscreen |

## Save and resume

During dialogue, press **Space**, then select **Save**. Use Up or Down to select a slot and Left or Right to move six slots. Press **C** to choose and **C** again to confirm. Press **V** to decline an overwrite. After **Game Saved**, press **C** to return to the list and **V** to resume.

Use **Load** from the title or system menu to restore a slot. Load lists only occupied slots. Before backing up, close the game. Copy the entire `data/limited_v/savedata0` directory, including the `.slots` metadata folder.

## Troubleshooting

Set these environment variables before launching. Use a fresh terminal to return to the defaults.

| Variable | Effect |
| --- | --- |
| `DIABOLIK_ENGLISH=0` | Disable English name, prompt and control overrides. Names already written to saves remain unchanged. |
| `DIABOLIK_DEFER_READBACK=0` | Copy completed frames back to guest memory immediately if images look stale. |
| `DIABOLIK_NATIVE_PRESENT=0` | Use the SDL texture upload path if the display is blank or distorted. |
| `DIABOLIK_ZERO_COPY=0` | Disable direct sampling of hardware video textures if movies look wrong. |
| `DIABOLIK_GPU_VIDEO=0` | Try software H.264 decoding while retaining GPU drawing. |
| `DIABOLIK_GPU_GXM=0` | Use software drawing. Video decoding also defaults to software in this mode. |
| `DIABOLIK_GXM_STATS=1` | Print draw counts, frame submission intervals, video decode counts and framebuffer transfers at exit. |
| `DIABOLIK_AUDIO_STATS=1` | Report queued and dropped blocks, empty queues, mixer activity and clipping at exit. |

When reporting a problem, include the scene, the last successful action, the rendering mode and whether sound, input or the image stopped. Keep game data, saves and personal file paths out of reports.
