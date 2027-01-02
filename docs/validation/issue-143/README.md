# Cemetery courtyard and alley

The [cemetery views in #143](https://github.com/portingpete/The-Darkness-Recomp/issues/143)
show 21 FPS toward the GARAGE sign and 60 FPS facing a brick corner.
On [Windows v0.1.12](https://github.com/portingpete/The-Darkness-Recomp/releases/tag/v0.1.12)
this PC held 60 FPS in both directions. The camera angles differ from the
report and the courtyard lamp was lit here. These tests cover neither
Canal Street Station nor Steam Deck performance.

**Very near cut the median courtyard draw count by 411 to 462 per frame**
compared with the default Near runs. The walls on either side of the GARAGE
sign also got darker. Original removes the extra cap and preserves the
[level's own ranges](../../../runtime/native/draw_distance.cpp).

## Results

Each pair shows the medians for the first and second visits. CPU columns
estimate engine thread time in milliseconds per frame from cycle counts.
The [per-visit data](measurements.csv) also include frame intervals, display
and process CPU estimates, render time and geometry uploads.

| Run | Distance | CPU setting | Courtyard draws | Courtyard CPU | Alley draws | Alley CPU |
| ---: | --- | --- | ---: | ---: | ---: | ---: |
| 1 | Near | Standard | 2984 / 2942 | 4.095 / 4.144 | 602 / 602 | 1.327 / 1.340 |
| 2 | Very near | Standard | 2522 / 2522 | 3.294 / 3.402 | 601 / 601 | 1.341 / 1.311 |
| 3 | Original | Standard | 3149 / 3145 | 4.471 / 4.583 | 803 / 803 | 1.483 / 1.474 |
| 4 | Near | Standard | 2937 / 2933 | 4.052 / 4.077 | 519 / 520 | 1.262 / 1.260 |
| 5 | Near | Wait for work | 2943 / 2943 | 4.075 / 4.131 | 461 / 461 | 1.273 / 1.243 |

In the courtyard, run 2 used 0.675 to 0.801 ms less engine CPU time per
frame than the corresponding visits in runs 1 and 4. Those two default
runs differed by at most 0.067 ms there. The alley draw counts varied
even at the same setting. Small changes in position can affect visibility.

With Near, the courtyard process CPU estimates fell from 32.44 and 32.53 ms
per frame in run 4 to 19.66 and 19.82 ms in run 5. These estimates include
work across threads and can exceed the frame interval. We didn't measure
power or temperature. See the [earlier polling tests](../issue-117/README.md).

## Repeat the comparison

1. Use a separate profile for each run. Loading a mission can autosave.
   For direct launches, pass `--game-dir DUMP --user-data-dir DIR` with the
   extracted game folder and a fresh directory. Add
   [`--frame-timeline DIR/frames.csv`](../../../RENDERING.md#frame-drop-timeline).
   The test used `--graphics dxvk` with the optional Windows DXVK files.
   In RecompLauncher use **Display > Object draw distance**. On the command
   line use `--draw-distance 1500` for Near, `1000` for Very near or `0` for
   Original. Use Standard (`--app-poll yield`) for runs 1 through 4. For run 5
   keep Near and select **Display > CPU use between frames > Wait for work
   (experimental)** or pass `--app-poll notify`.
2. Press F5, select **Chapter 1: Cemetery - stage 1** and press **Load**.
   Descend the stairs in `NY1_Cemetery:ny1+layer1`.
   Turn left before the red SERVICE ENTRANCE doors. Pass the table and
   pipes, turn right and open the gray door. Outside, turn right and
   follow the church windows to the brick wall under a light.
3. With both pistols out, turn toward the lamp post and GARAGE sign.
   Keep the church columns on your left and the brick wall on your right.
   Turn in place to face the graffiti and two lights at the brick corner.
   Repeat the two views in order. For a manual check, tap F9 once at the
   start of each view and keep the camera still for 9.5 seconds. Repeat
   the test if the pose, lighting or position changes between visits.
   The [earlier graveyard route](../issue-117/graveyard.md) stops elsewhere.

## Measurement details

- Intel Core i9-14900K, GeForce RTX 5080, DXVK 3.2, 1920 × 1080 windowed,
  60 FPS limit, buffered queue, RGBA textures, default FOV, light flicker
  reduction on, AA and VSync off. Runs used a separate Windows desktop,
  muted audio and below-normal priority.
- A separate movement trace placed the first stop near (−356, −135, 5.46).
  Yaw and pitch were about −26° and 7.7° facing the street, then 123° and
  8.9° facing the corner. Timing runs omitted that trace.
- Each run used the same 78-line input script. Visual checks on the way
  took varying amounts of time. We checked landmarks and matched features
  at 960 × 540, masking the upper-left overlay, reticle and lower foreground.
  All 40 comparisons between corresponding views met the limits of 16 pixels
  median displacement and 30 at the 90th percentile. We excluded an earlier
  Wait for work run because both pistols disappeared in the last capture.
- We aligned scripted waits with the frame clock using the median offset of
  input timestamps. Trimming 700 ms at each end left 485 complete intervals
  per visit. Both endpoints had to be consecutive world frames with
  successful presentation calls. The CSV counts intervals of 25 ms or
  longer in `ge25ms`.
- Across 20 visits, the application recorded 59.9946 to 60.0038 FPS.
  The longest interval was 17.737 ms. No visit recorded an image upload or
  vertex shader compilation. Each run had one unmatched GPU result outside
  these intervals. The timeline cannot measure delivery to the panel.
