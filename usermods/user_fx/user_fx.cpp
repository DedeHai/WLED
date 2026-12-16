#include "wled.h"

// for information how FX metadata strings work see https://kno.wled.ge/interfaces/json-api/#effect-metadata

// paletteBlend: 0 - wrap when moving, 1 - always wrap, 2 - never wrap, 3 - none (undefined)
#define PALETTE_SOLID_WRAP   (paletteBlend == 1 || paletteBlend == 3)

#define indexToVStrip(index, stripNr) ((index) | (int((stripNr)+1)<<16))

// static effect, used if an effect fails to initialize
static void mode_static(void) {
  SEGMENT.fill(SEGCOLOR(0));
}

#define FX_FALLBACK_STATIC { mode_static(); return; }

// If you define configuration options in your class and need to reference them in your effect function, add them here.
// If you only need to use them in your class you can define them as class members instead.
// bool myConfigValue = false;

/////////////////////////
//  User FX functions  //
/////////////////////////

// Diffusion Fire: fire effect intended for 2D setups smaller than 16x16
static void mode_diffusionfire(void) {
  if (!strip.isMatrix || !SEGMENT.is2D())
    FX_FALLBACK_STATIC;  // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const auto XY = [&](int x, int y) { return x + y * cols; };

  const uint8_t refresh_hz = map(SEGMENT.speed, 0, 255, 20, 80);
  const unsigned refresh_ms = 1000 / refresh_hz;
  const int16_t diffusion = map(SEGMENT.custom1, 0, 255, 0, 100);
  const uint8_t spark_rate = SEGMENT.intensity;
  const uint8_t turbulence = SEGMENT.custom2;

unsigned dataSize = cols * rows;  // SEGLEN (virtual length) is equivalent to vWidth()*vHeight() for 2D
  if (!SEGENV.allocateData(dataSize))
    FX_FALLBACK_STATIC;  // allocation failed

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
    SEGENV.step = 0;
  }

  if ((strip.now - SEGENV.step) >= refresh_ms) {
    // Keep for ≤~1 KiB; otherwise consider heap or reuse SEGENV.data as scratch.
    uint8_t tmp_row[cols];
    SEGENV.step = strip.now;
    // scroll up
    for (unsigned y = 1; y < rows; y++)
      for (unsigned x = 0; x < cols; x++) {
        unsigned src = XY(x, y);
        unsigned dst = XY(x, y - 1);
        SEGENV.data[dst] = SEGENV.data[src];
      }

    if (hw_random8() > turbulence) {
      // create new sparks at bottom row
      for (unsigned x = 0; x < cols; x++) {
        uint8_t p = hw_random8();
        if (p < spark_rate) {
          unsigned dst = XY(x, rows - 1);
          SEGENV.data[dst] = 255;
        }
      }
    }

    // diffuse
    for (unsigned y = 0; y < rows; y++) {
      for (unsigned x = 0; x < cols; x++) {
        unsigned v = SEGENV.data[XY(x, y)];
        if (x > 0) {
          v += SEGENV.data[XY(x - 1, y)];
        }
        if (x < (cols - 1)) {
          v += SEGENV.data[XY(x + 1, y)];
        }
        tmp_row[x] = min(255, (int)(v * 100 / (300 + diffusion)));
      }

      for (unsigned x = 0; x < cols; x++) {
        SEGENV.data[XY(x, y)] = tmp_row[x];
        if (SEGMENT.check1) {
          uint32_t color = SEGMENT.color_from_palette(tmp_row[x], true, false, 0);
          SEGMENT.setPixelColorXY(x, y, color);
        } else {
          uint32_t base = SEGCOLOR(0);
          SEGMENT.setPixelColorXY(x, y, color_fade(base, tmp_row[x]));
        }
      }
    }
  }
}
static const char _data_FX_MODE_DIFFUSIONFIRE[] PROGMEM = "Diffusion Fire@!,Spark rate,Diffusion Speed,Turbulence,,Use palette;;Color;;2;pal=35";


/*
 * Spinning Wheel effect - LED animates around 1D strip (or each column in a 2D matrix), slows down and stops at random position
 *  Created by Bob Loeffler and claude.ai
 *  First slider (Spin speed) is for the speed of the moving/spinning LED (random number within a narrow speed range).
 *     If value is 0, a random speed will be selected from the full range of values.
 *  Second slider (Spin slowdown start time) is for how long before the slowdown phase starts (random number within a narrow time range).
 *     If value is 0, a random time will be selected from the full range of values.
 *  Third slider (Spinner size) is for the number of pixels that make up the spinner.
 *  Fourth slider (Spin delay) is for how long it takes for the LED to start spinning again after the previous spin.
 *  The first checkbox allows the spinner to spin. If it's enabled, the spinner will do its thing. If it's not enabled, it will wait for the user to enable
 *     it either by clicking the checkbox or by pressing a physical button (e.g. using a playlist to run a couple presets that have JSON API codes).
 *  The second checkbox sets "color per block" mode. Enabled means that each spinner block will be the same color no matter what its LED position is.
 *  The third checkbox enables synchronized restart (all spinners restart together instead of individually).
 *  aux0 stores the settings checksum to detect changes
 *  aux1 stores the color scale for performance
 */

static void mode_spinning_wheel(void) {
  if (SEGLEN < 1) FX_FALLBACK_STATIC;

  unsigned strips = SEGMENT.nrOfVStrips();
  if (strips == 0) FX_FALLBACK_STATIC;

  constexpr unsigned stateVarsPerStrip = 8;
  unsigned dataSize = sizeof(uint32_t) * stateVarsPerStrip;
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC;
  uint32_t* state = reinterpret_cast<uint32_t*>(SEGENV.data);
  // state[0] = current position (fixed point: upper 16 bits = position, lower 16 bits = fraction)
  // state[1] = velocity (fixed point: pixels per frame * 65536)
  // state[2] = phase (0=fast spin, 1=slowing, 2=wobble, 3=stopped)
  // state[3] = stop time (when phase 3 was entered)
  // state[4] = wobble step (0=at stop pos, 1=moved back, 2=returned to stop)
  // state[5] = slowdown start time (when to transition from phase 0 to phase 1)
  // state[6] = wobble timing (for 200ms / 400ms / 300ms delays)
  // state[7] = store the stop position per strip

  // state[] index values for easier readability
  constexpr unsigned CUR_POS_IDX       = 0;  // state[0]
  constexpr unsigned VELOCITY_IDX      = 1;
  constexpr unsigned PHASE_IDX         = 2;
  constexpr unsigned STOP_TIME_IDX     = 3;
  constexpr unsigned WOBBLE_STEP_IDX   = 4;
  constexpr unsigned SLOWDOWN_TIME_IDX = 5;
  constexpr unsigned WOBBLE_TIME_IDX   = 6;
  constexpr unsigned STOP_POS_IDX      = 7;

  SEGMENT.fill(SEGCOLOR(1));

  // Handle random seeding globally (outside the virtual strip)
  if (SEGENV.call == 0) {
    SEGENV.aux1 = (255 << 8) / SEGLEN; // Cache the color scaling
  }

  // Check if settings changed (do this once, not per virtual strip)
  uint32_t settingssum = SEGMENT.speed + SEGMENT.intensity + SEGMENT.custom1 + SEGMENT.custom3 + SEGMENT.check1 + SEGMENT.check3;
  bool settingsChanged = (SEGENV.aux0 != settingssum);
  if (settingsChanged) {
    SEGENV.aux0 = settingssum;
  }

  // Check if all spinners are stopped and ready to restart (for synchronized restart)
  bool allReadyToRestart = true;
  if (SEGMENT.check3) {
    uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);
    uint16_t spin_delay = map(SEGMENT.custom3, 0, 31, 2000, 15000);
    uint32_t now = strip.now;

    for (unsigned stripNr = 0; stripNr < strips; stripNr += spinnerSize) {
      uint32_t* stripState = &state[stripNr * stateVarsPerStrip];
      // Check if this spinner is stopped AND has waited its delay
      if (stripState[PHASE_IDX] != 3 || stripState[STOP_TIME_IDX] == 0) {
        allReadyToRestart = false;
        break;
      }
      // Check if delay has elapsed
      if ((now - stripState[STOP_TIME_IDX]) < spin_delay) {
        allReadyToRestart = false;
        break;
      }
    }
  }
 
  struct virtualStrip {
    static void runStrip(uint16_t stripNr, uint32_t* state, bool settingsChanged, bool allReadyToRestart, unsigned strips) {
      uint8_t phase = state[PHASE_IDX];
      uint32_t now = strip.now;

      // Check for restart conditions
      bool needsReset = false;
      if (SEGENV.call == 0) {
        needsReset = true;
      } else if (settingsChanged && SEGMENT.check1) {
        needsReset = true;
      } else if (phase == 3 && state[STOP_TIME_IDX] != 0) {
          // If synchronized restart is enabled, only restart when all strips are ready
          if (SEGMENT.check3) {
            if (allReadyToRestart) {
              needsReset = true;
            }
          } else {
            // Normal mode: restart after individual strip delay
            uint16_t spin_delay = map(SEGMENT.custom3, 0, 31, 2000, 15000);
            if ((now - state[STOP_TIME_IDX]) >= spin_delay) {
              needsReset = true;
            }
          }
      }

      // Initialize or restart
      if (needsReset && SEGMENT.check1) {   // spin the spinner(s) only if the "Spin me!" checkbox is enabled
        state[CUR_POS_IDX] = 0;

        // Set velocity
        uint16_t speed = map(SEGMENT.speed, 0, 255, 300, 800);
        if (speed == 300) {  // random speed (user selected 0 on speed slider)
          state[VELOCITY_IDX] = hw_random16(200, 900) * 655;   // fixed-point velocity scaling (approx. 65536/100) 
        } else {
          state[VELOCITY_IDX] = hw_random16(speed - 100, speed + 100) * 655;
        }

        // Set slowdown start time
        uint16_t slowdown = map(SEGMENT.intensity, 0, 255, 3000, 5000);
        if (slowdown == 3000) {  // random slowdown start time (user selected 0 on intensity slider)
          state[SLOWDOWN_TIME_IDX] = now + hw_random16(2000, 6000);
        } else {
          state[SLOWDOWN_TIME_IDX] = now + hw_random16(slowdown - 1000, slowdown + 1000);
        }

        state[PHASE_IDX] = 0;
        state[STOP_TIME_IDX] = 0;
        state[WOBBLE_STEP_IDX] = 0;
        state[WOBBLE_TIME_IDX] = 0;
        state[STOP_POS_IDX] = 0; // Initialize stop position
        phase = 0;
      }

      uint32_t pos_fixed = state[CUR_POS_IDX];
      uint32_t velocity = state[VELOCITY_IDX];
      
      // Phase management
      if (phase == 0) {
        // Fast spinning phase
        if ((int32_t)(now - state[SLOWDOWN_TIME_IDX]) >= 0) {
          phase = 1;
          state[PHASE_IDX] = 1;
        }
      } else if (phase == 1) {
        // Slowing phase - apply deceleration
        uint32_t decel = velocity / 80;
        if (decel < 100) decel = 100;

        velocity = (velocity > decel) ? velocity - decel : 0;
        state[VELOCITY_IDX] = velocity;

        // Check if stopped
        if (velocity < 2000) {
          velocity = 0;
          state[VELOCITY_IDX] = 0;
          phase = 2;
          state[PHASE_IDX] = 2;
          state[WOBBLE_STEP_IDX] = 0;
          uint16_t stop_pos = (pos_fixed >> 16) % SEGLEN;
          state[STOP_POS_IDX] = stop_pos;
          state[WOBBLE_TIME_IDX] = now;
        }
      } else if (phase == 2) {
        // Wobble phase (moves the LED back one and then forward one)
        uint32_t wobble_step = state[WOBBLE_STEP_IDX];
        uint16_t stop_pos = state[STOP_POS_IDX];
        uint32_t elapsed = now - state[WOBBLE_TIME_IDX];

        if (wobble_step == 0 && elapsed >= 200) {
          // Move back one LED from stop position
          uint16_t back_pos = (stop_pos == 0) ? SEGLEN - 1 : stop_pos - 1;
          pos_fixed = ((uint32_t)back_pos) << 16;
          state[CUR_POS_IDX] = pos_fixed;
          state[WOBBLE_STEP_IDX] = 1;
          state[WOBBLE_TIME_IDX] = now;
        } else if (wobble_step == 1 && elapsed >= 400) {
          // Move forward to the stop position
          pos_fixed = ((uint32_t)stop_pos) << 16;
          state[CUR_POS_IDX] = pos_fixed;
          state[WOBBLE_STEP_IDX] = 2;
          state[WOBBLE_TIME_IDX] = now;
        } else if (wobble_step == 2 && elapsed >= 300) {
          // Wobble complete, enter stopped phase
          phase = 3;
          state[PHASE_IDX] = 3;
          state[STOP_TIME_IDX] = now;
        }
      }

      // Update position (phases 0 and 1 only)
      if (phase == 0 || phase == 1) {
        pos_fixed += velocity;
        state[CUR_POS_IDX] = pos_fixed;
      }

      // Draw LED for all phases
      uint16_t pos = (pos_fixed >> 16) % SEGLEN;

      uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);

      // Calculate color once per spinner block (based on strip number, not position)
      uint8_t hue;
      if (SEGMENT.check2) {
        // Each spinner block gets its own color based on strip number
        uint16_t numSpinners = max(1U, (strips + spinnerSize - 1) / spinnerSize);
        hue = (uint32_t)(255) * (stripNr / spinnerSize) / numSpinners;
      } else {
        // Color changes with position
        hue = (SEGENV.aux1 * pos) >> 8;
      }

      uint32_t color = ColorFromPalette(SEGPALETTE, hue, 255, LINEARBLEND);

      // Draw the spinner with configurable size (1-10 LEDs)
      for (int8_t x = 0; x < spinnerSize; x++) {
        for (uint8_t y = 0; y < spinnerSize; y++) {
          uint16_t drawPos = (pos + y) % SEGLEN;
          int16_t drawStrip = stripNr + x;

          // Wrap horizontally if needed, or skip if out of bounds
          if (drawStrip >= 0 && drawStrip < strips) {
            SEGMENT.setPixelColor(indexToVStrip(drawPos, drawStrip), color);
          }
        }
      }
    }
  };

  for (unsigned stripNr = 0; stripNr < strips; stripNr++) {
    // Only run on strips that are multiples of spinnerSize to avoid overlap
    uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);
    if (stripNr % spinnerSize == 0) {
      virtualStrip::runStrip(stripNr, &state[stripNr * stateVarsPerStrip], settingsChanged, allReadyToRestart, strips);
    }
  }
}
static const char _data_FX_MODE_SPINNINGWHEEL[] PROGMEM = "Spinning Wheel@Speed (0=random),Slowdown (0=random),Spinner size,,Spin delay,Spin me!,Color per block,Sync restart;!,!;!;;m12=1,c1=1,c3=8,o1=1,o3=1";


/*
/  Lava Lamp 2D effect
*   Uses particles to simulate rising blobs of "lava" or wax
*   Particles slowly rise, merge to create organic flowing shapes, and then fall to the bottom to start again
*   Created by Bob Loeffler using claude.ai
*   The first slider sets the number of active blobs
*   The second slider sets the size range of the blobs
*   The third slider sets the damping value for horizontal blob movement
*   The Attract checkbox sets the attraction of blobs (checked will make the blobs attract other close blobs horizontally)
*   The Keep Color Ratio checkbox sets whether we preserve the color ratio when displaying pixels that are in 2 or more overlapping blobs
*   aux0 keeps track of the blob size value
*   aux1 keeps track of the number of blobs
*/

typedef struct LavaParticle {
  float    x, y;         // Position
  float    vx, vy;       // Velocity
  float    size;         // Blob size
  uint8_t  hue;          // Color
  bool     active;       // will not be displayed if false
  uint16_t delayTop;     // number of frames to wait at top before falling again
  bool     idleTop;      // sitting idle at the top
  uint16_t delayBottom;  // number of frames to wait at bottom before rising again
  bool     idleBottom;   // sitting idle at the bottom
} LavaParticle;

static void mode_2D_lavalamp(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const uint16_t cols = SEG_W;
  const uint16_t rows = SEG_H;
  constexpr float MAX_BLOB_RADIUS = 20.0f;  // cap to prevent frame rate drops on large matrices
  constexpr size_t MAX_LAVA_PARTICLES = 34;  // increasing this value could cause slowness for large matrices
  constexpr size_t MAX_TOP_FPS_DELAY = 900;  // max delay when particles are at the top
  constexpr size_t MAX_BOTTOM_FPS_DELAY = 1200;  // max delay when particles are at the bottom

  // Allocate per-segment storage
  if (!SEGENV.allocateData(sizeof(LavaParticle) * MAX_LAVA_PARTICLES)) FX_FALLBACK_STATIC;
  LavaParticle* lavaParticles = reinterpret_cast<LavaParticle*>(SEGENV.data);

  // Initialize particles on first call
  if (SEGENV.call == 0) {
    for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
      lavaParticles[i].active = false;
    }
  }

  // Track particle size and particle count slider changes, re-initialize if either changes
  uint8_t currentNumParticles = (SEGMENT.intensity >> 3) + 3;
  uint8_t currentSize = SEGMENT.custom1;
  if (currentNumParticles > MAX_LAVA_PARTICLES) currentNumParticles = MAX_LAVA_PARTICLES;
  bool needsReinit = (currentSize != SEGENV.aux0) || (currentNumParticles != SEGENV.aux1);

  if (needsReinit) {
    for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
      lavaParticles[i].active = false;
    }
    SEGENV.aux0 = currentSize;
    SEGENV.aux1 = currentNumParticles;
  }

  uint8_t size = currentSize;
  uint8_t numParticles = currentNumParticles;

  // blob size based on matrix width
  const float minSize = cols * 0.15f; // Minimum 15% of width
  const float maxSize = cols * 0.4f;  // Maximum 40% of width
  float sizeRange = (maxSize - minSize) * (size / 255.0f);
  int rangeInt = max(1, (int)(sizeRange));

  // calculate the spawning area for the particles
  const float spawnXStart = cols * 0.20f;
  const float spawnXWidth = cols * 0.60f;
  int spawnX = max(1, (int)(spawnXWidth));

  bool preserveColorRatio = SEGMENT.check3;

  // Spawn new particles at the bottom near the center
  for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
    if (!lavaParticles[i].active && hw_random8() < 32) { // spawn when slot available
      // Spawn in the middle 60% of the matrix width
      lavaParticles[i].x = spawnXStart + (float)hw_random16(spawnX);
      lavaParticles[i].y = rows - 1;
      lavaParticles[i].vx = (hw_random16(7) - 3) / 250.0f;
      lavaParticles[i].vy = -(hw_random16(20) + 10) / 100.0f * 0.3f;

      lavaParticles[i].size = minSize + (float)hw_random16(rangeInt);
      if (lavaParticles[i].size > MAX_BLOB_RADIUS) lavaParticles[i].size = MAX_BLOB_RADIUS;

      lavaParticles[i].hue = hw_random8();
      lavaParticles[i].active = true;

      // Set random delays when particles are at top and bottom
      lavaParticles[i].delayTop = hw_random16(MAX_TOP_FPS_DELAY);
      lavaParticles[i].delayBottom = hw_random16(MAX_BOTTOM_FPS_DELAY);
      lavaParticles[i].idleBottom = true;
      break;
    }
  }

  // Fade background slightly for trailing effect
  SEGMENT.fadeToBlackBy(40);

  // Update and draw particles
  int activeCount = 0;
  unsigned long currentMillis = strip.now;
  for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
    if (!lavaParticles[i].active) continue;
    activeCount++;

    // Keep particle count on target by deactivating excess particles
    if (activeCount > numParticles) {
      lavaParticles[i].active = false;
      activeCount--;
      continue;
    }

    LavaParticle *p = &lavaParticles[i];

    // Physics update
    p->x += p->vx;
    p->y += p->vy;

    // Optional particle/blob attraction
    if (SEGMENT.check2) {
      for (int j = 0; j < MAX_LAVA_PARTICLES; j++) {
        if (i == j || !lavaParticles[j].active) continue;

        LavaParticle *other = &lavaParticles[j];

        // Skip attraction if moving in same vertical direction (both up or both down)
        if ((p->vy < 0 && other->vy < 0) || (p->vy > 0 && other->vy > 0)) continue;

        float dx = other->x - p->x;
        float dy = other->y - p->y;

        // Apply weak horizontal attraction only
        float attractRange = p->size + other->size;
        float distSq = dx*dx + dy*dy;
        float attractRangeSq = attractRange * attractRange;
        if (distSq > 0 && distSq < attractRangeSq) {
          float dist = sqrtf(distSq); // Only compute sqrt when needed
          float force = (1.0f - (dist / attractRange)) * 0.0001f;
          p->vx += (dx / dist) * force;
        }
      }
    }

    // Horizontal oscillation (makes it more organic)
    float damping= map(SEGMENT.custom2, 0, 255, 97, 87) / 100.0f;
    p->vx += sin((currentMillis / 1000.0f + i) * 0.5f) * 0.002f; // Reduced oscillation
    p->vx *= damping; // damping for more or less horizontal drift

    // Bounce off sides (don't affect vertical velocity)
    if (p->x < 0) {
      p->x = 0;
      p->vx = abs(p->vx); // reverse horizontal
    }
    if (p->x >= cols) {
      p->x = cols - 1;
      p->vx = -abs(p->vx); // reverse horizontal
    }

    // Adjust rise/fall velocity depending on approx distance from heat source (at bottom)
    // In top 1/4th of rows...
    if (p->y < rows * .25f) {
      if (p->vy >= 0) {  // if going down, delay the particles so they won't go down immediately
        if (p->delayTop > 0 && p->idleTop) {
          p->vy = 0.0f;
          p->delayTop--;
          p->idleTop = true;
        } else {
          p->vy = 0.01f;
          p->delayTop = hw_random16(MAX_TOP_FPS_DELAY);
          p->idleTop = false;
        }
      } else if (p->vy <= 0) {  // if going up, slow down the rise rate
        p->vy = -0.03f;
      }
    }

    // In next 1/4th of rows...
    if (p->y <= rows * .50f && p->y >= rows * .25f) {
      if (p->vy > 0) {  // if going down, speed up the fall rate
        p->vy = 0.03f;
      } else if (p->vy <= 0) {  // if going up, speed up the rise rate a little more
        p->vy = -0.05f;
      }
    }

    // In next 1/4th of rows...
    if (p->y <= rows * .75f && p->y >= rows * .50f) {
      if (p->vy > 0) {  // if going down, speed up the fall rate a little more
        p->vy = 0.04f;
      } else if (p->vy <= 0) {  // if going up, speed up the rise rate
        p->vy = -0.03f;
      }
    }

    // In bottom 1/4th of rows...
    if (p->y > rows * .75f) {
      if (p->vy >= 0) {  // if going down, slow down the fall rate
        p->vy = 0.02f;
      } else if (p->vy <= 0) {  // if going up, delay the particles so they won't go up immediately
        if (p->delayBottom > 0 && p->idleBottom) {
          p->vy = 0.0f;
          p->delayBottom--;
          p->idleBottom = true;
        } else {
          p->vy = -0.01f;
          p->delayBottom = hw_random16(MAX_BOTTOM_FPS_DELAY);
          p->idleBottom = false;
        }
      }
    }

    // Boundary handling with reversal of direction
    // When reaching TOP (y=0 area), reverse to fall back down, but need to delay first
    if (p->y <= 0.5f * p->size) {
      p->y = 0.5f * p->size;
      if (p->vy < 0) {
        p->vy = 0.005f;  // set to a tiny positive value to start falling very slowly
        p->idleTop = true;
      }
    }

    // When reaching BOTTOM (y=rows-1 area), reverse to rise back up, but need to delay first
    if (p->y >= rows - 0.5f * p->size) {
      p->y = rows - 0.5f * p->size;
      if (p->vy > 0) {
        p->vy = -0.005f;  // set to a tiny negative value to start rising very slowly
        p->idleBottom = true;
      }
    }

    // Get color
    uint32_t color;
    color = SEGMENT.color_from_palette(p->hue, true, PALETTE_SOLID_WRAP, 0);

    // Extract RGB and apply life/opacity
    uint8_t w = (W(color) * 255) >> 8;
    uint8_t r = (R(color) * 255) >> 8;
    uint8_t g = (G(color) * 255) >> 8;
    uint8_t b = (B(color) * 255) >> 8;

    // Draw blob with sub-pixel accuracy using bilinear distribution
    float sizeSq = p->size * p->size;

    // Get fractional offsets of particle center
    float fracX = p->x - floorf(p->x);
    float fracY = p->y - floorf(p->y);
    int centerX = (int)floorf(p->x);
    int centerY = (int)floorf(p->y);

    for (int dy = -(int)p->size - 1; dy <= (int)p->size + 1; dy++) {
      for (int dx = -(int)p->size - 1; dx <= (int)p->size + 1; dx++) {
        int px = centerX + dx;
        int py = centerY + dy;

        if (px < 0 || px >= cols || py < 0 || py >= rows) continue;

        // Sub-pixel distance: measure from true float center to pixel center
        float subDx = dx - fracX;  // distance from true center to this pixel's center
        float subDy = dy - fracY;
        float distSq = subDx * subDx + subDy * subDy;

        if (distSq < sizeSq) {
          float intensity = 1.0f - (distSq / sizeSq);
          intensity = intensity * intensity; // smooth falloff

          uint8_t bw = (uint8_t)(w * intensity);
          uint8_t br = (uint8_t)(r * intensity);
          uint8_t bg = (uint8_t)(g * intensity);
          uint8_t bb = (uint8_t)(b * intensity);

          uint32_t existing = SEGMENT.getPixelColorXY(px, py);
          uint32_t newColor = RGBW32(br, bg, bb, bw);
          SEGMENT.setPixelColorXY(px, py, color_add(existing, newColor, preserveColorRatio ? true : false));
        }
      }
    }
  }
}
static const char _data_FX_MODE_2D_LAVALAMP[] PROGMEM = "Lava Lamp@,# of blobs,Blob size,H. Damping,,,Attract,Keep Color Ratio;;!;2;ix=64,c2=192,o2=1,o3=1,pal=47";


/*
/  Magma effect
*   2D magma/lava animation
*   Adapted from FireLamp_JeeUI implementation (https://github.com/DmytroKorniienko/FireLamp_JeeUI/tree/dev)
*   Original idea by SottNick, remastered by kostyamat
*   Adapted to WLED by Bob Loeffler and claude.ai
*   First slider (speed) is for the speed or flow rate of the moving magma.
*   Second slider (intensity) is for the height of the magma.
*   Third slider (lava bombs) is for the number of lava bombs (particles).  The max # is 1/2 the number of columns on the 2D matrix.
*   Fourth slider (gravity) is for how high the lava bombs will go.
*   The checkbox (check2) is for whether the lava bombs can be seen in the magma or behind it.
*/

// Draw the magma
static void drawMagma(const uint16_t width, const uint16_t height, float *ff_y, float *ff_z, uint8_t *shiftHue) {
  // Noise parameters - adjust these for different magma characteristics
  // deltaValue: higher = more detailed/turbulent magma
  // deltaHue: higher = taller magma structures
  constexpr uint8_t magmaDeltaValue = 12U;
  constexpr uint8_t magmaDeltaHue   = 10U;

  uint16_t ff_y_int = (uint16_t)*ff_y;
  uint16_t ff_z_int = (uint16_t)*ff_z;

  for (uint16_t i = 0; i < width; i++) {
    for (uint16_t j = 0; j < height; j++) {
      // Generate Perlin noise value (0-255)
      uint8_t noise = perlin8(i * magmaDeltaValue, (j + ff_y_int + hw_random8(2)) * magmaDeltaHue, ff_z_int);
      uint8_t paletteIndex = qsub8(noise, shiftHue[j]);  // Apply the vertical fade gradient
      CRGB col = SEGMENT.color_from_palette(paletteIndex, false, PALETTE_SOLID_WRAP, 0);  // Get color from palette
      SEGMENT.addPixelColorXY(i, height - 1 - j, col);  // magma rises from bottom of display
    }
  }
}

// Move and draw lava bombs (particles)
static void drawLavaBombs(const uint16_t width, const uint16_t height, float *particleData, float gravity, uint8_t particleCount) {
  for (uint16_t i = 0; i < particleCount; i++) {
    uint16_t idx = i * 4;

    particleData[idx + 3] -= gravity;
    particleData[idx + 0] += particleData[idx + 2];
    particleData[idx + 1] += particleData[idx + 3];

    float posX = particleData[idx + 0];
    float posY = particleData[idx + 1];

    if (posY > height + height / 4) {
      particleData[idx + 3] = -particleData[idx + 3] * 0.8f;
    }

    if (posY < (float)(height / 8) - 1.0f || posX < 0 || posX >= width) {
      particleData[idx + 0] = hw_random(0, width * 100) / 100.0f;
      particleData[idx + 1] = hw_random(0, height * 25) / 100.0f;
      particleData[idx + 2] = hw_random(-75, 75) / 100.0f;

      float baseVelocity = hw_random(60, 120) / 100.0f;
      if (hw_random8() < 50) {
        baseVelocity *= 1.6f;
      }
      particleData[idx + 3] = baseVelocity;
      continue;
    }

    int16_t xi = (int16_t)posX;
    int16_t yi = (int16_t)posY;

    if (xi >= 0 && xi < width && yi >= 0 && yi < height) {
      // Get a random color from the current palette
      uint8_t randomIndex = hw_random8(64, 128);
      CRGB pcolor = ColorFromPalette(SEGPALETTE, randomIndex, 255, LINEARBLEND);

      // Pre-calculate anti-aliasing weights
      float xf = posX - xi;
      float yf = posY - yi;
      float ix = 1.0f - xf;
      float iy = 1.0f - yf;

      uint8_t w0 = 255 * ix * iy;
      uint8_t w1 = 255 * xf * iy;
      uint8_t w2 = 255 * ix * yf;
      uint8_t w3 = 255 * xf * yf;

      int16_t yFlipped = height - 1 - yi;  // Flip Y coordinate

      SEGMENT.addPixelColorXY(xi, yFlipped, pcolor.scale8(w0));
      if (xi + 1 < width) 
        SEGMENT.addPixelColorXY(xi + 1, yFlipped, pcolor.scale8(w1));
      if (yFlipped - 1 >= 0)
        SEGMENT.addPixelColorXY(xi, yFlipped - 1, pcolor.scale8(w2));
      if (xi + 1 < width && yFlipped - 1 >= 0)
        SEGMENT.addPixelColorXY(xi + 1, yFlipped - 1, pcolor.scale8(w3));
    }
  }
}

static void mode_2D_magma(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC;  // not a 2D set-up
  const uint16_t width = SEG_W;
  const uint16_t height = SEG_H;
  const uint8_t MAGMA_MAX_PARTICLES = width / 2;
  if (MAGMA_MAX_PARTICLES < 2) FX_FALLBACK_STATIC;  // matrix too narrow for lava bombs
  constexpr size_t SETTINGS_SUM_BYTES = 4; // 4 bytes for settings sum

  // Allocate memory: particles (4 floats each) + 2 floats for noise counters + shiftHue cache + settingsSum
  const uint16_t dataSize = (MAGMA_MAX_PARTICLES * 4 + 2) * sizeof(float) + height * sizeof(uint8_t) + SETTINGS_SUM_BYTES;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC;  // allocation failed

  float* particleData = reinterpret_cast<float*>(SEGENV.data);
  float* ff_y = &particleData[MAGMA_MAX_PARTICLES * 4];
  float* ff_z = &particleData[MAGMA_MAX_PARTICLES * 4 + 1];
  uint32_t* settingsSumPtr = reinterpret_cast<uint32_t*>(&particleData[MAGMA_MAX_PARTICLES * 4 + 2]);
  uint8_t* shiftHue = reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(settingsSumPtr) + SETTINGS_SUM_BYTES);

  // Check if settings changed
  uint32_t settingsKey = (uint32_t)SEGMENT.speed | ((uint32_t)SEGMENT.intensity << 8) |
      ((uint32_t)SEGMENT.custom1 << 16) | ((uint32_t)SEGMENT.custom2 << 24);
  bool settingsChanged = (*settingsSumPtr != settingsKey);

  if (SEGENV.call == 0 || settingsChanged) {
    // Intensity slider controls magma height
    uint16_t intensity = SEGMENT.intensity;
    uint16_t fadeRange = map(intensity, 0, 255, height / 3, height);

    // shiftHue controls the vertical color gradient (magma fades out toward top)
    for (uint16_t j = 0; j < height; j++) {
      if (j < fadeRange) {
        // prevent division issues and ensure smooth gradient
        if (fadeRange > 1) {
          shiftHue[j] = (uint8_t)(j * 255 / (fadeRange - 1));
        } else {
          shiftHue[j] = 0;  // Single row magma = no fade
        }
      } else {
        shiftHue[j] = 255;
      }
    }

    // Initialize all particles
    for (uint16_t i = 0; i < MAGMA_MAX_PARTICLES; i++) {
      uint16_t idx = i * 4;
      particleData[idx + 0] = hw_random(0, width * 100) / 100.0f;
      particleData[idx + 1] = hw_random(0, height * 25) / 100.0f;
      particleData[idx + 2] = hw_random(-75, 75) / 100.0f;

      float baseVelocity = hw_random(60, 120) / 100.0f;
      if (hw_random8() < 50) {
        baseVelocity *= 1.6f;
      }
      particleData[idx + 3] = baseVelocity;
    }
    *ff_y = 0.0f;
    *ff_z = 0.0f;
    *settingsSumPtr = settingsKey;
  }

  if (!shiftHue) FX_FALLBACK_STATIC;   // safety check

  // Speed control
  float speedfactor = SEGMENT.speed / 255.0f;
  speedfactor = speedfactor * speedfactor * 1.5f;
  if (speedfactor < 0.001f) speedfactor = 0.001f;

  // Gravity control
  float gravity = map(SEGMENT.custom2, 0, 255, 5, 20) / 100.0f;

  // Number of particles (lava bombs)
  uint8_t particleCount = map(SEGMENT.custom1, 0, 255, 0, MAGMA_MAX_PARTICLES);
  particleCount = constrain(particleCount, 0, MAGMA_MAX_PARTICLES);

  // Draw lava bombs in front of magma (or behind it)
  if (SEGMENT.check2) {
    drawMagma(width, height, ff_y, ff_z, shiftHue);
    SEGMENT.fadeToBlackBy(70);    // Dim the entire display to create trailing effect
    if (particleCount > 0) drawLavaBombs(width, height, particleData, gravity, particleCount);
  }
  else {
    if (particleCount > 0) drawLavaBombs(width, height, particleData, gravity, particleCount);
    SEGMENT.fadeToBlackBy(70);    // Dim the entire display to create trailing effect
    drawMagma(width, height, ff_y, ff_z, shiftHue);
  }

  // noise counters based on speed slider
  *ff_y += speedfactor * 2.0f;
  *ff_z += speedfactor;

  SEGENV.step++;
}
static const char _data_FX_MODE_2D_MAGMA[] PROGMEM = "Magma@Flow rate,Magma height,Lava bombs,Gravity,,,Bombs in front;;!;2;ix=192,c2=32,o2=1,pal=35";


/*
/  Ants (created by making modifications to the Rolling Balls code) - Bob Loeffler 2025
*   First slider is for the ants' speed.
*   Second slider is for the # of ants.
*   Third slider is for the Ants' size.
*   Fourth slider (custom2) is for blurring the LEDs in the segment.
*   Checkbox1 is for Gathering food (enabled if you want the ants to gather food, disabled if they are just walking).
*     We will switch directions when they get to the beginning or end of the segment when gathering food.
*     When gathering food, the Pass By option will automatically be enabled so they can drop off their food easier (and look for more food).
*   Checkbox2 is for Smear mode (enabled is smear pixel colors, disabled is no smearing)
*   Checkbox3 is for whether the ants will bump into each other (disabled) or just pass by each other (enabled)
*/

// Ant structure representing each ant's state
struct Ant {
  unsigned long lastBumpUpdate;  // the last time the ant bumped into another ant
  bool hasFood;
  float velocity;
  float position;  // (0.0 to 1.0 range)
};

constexpr unsigned MAX_ANTS = 32;
constexpr float MIN_COLLISION_TIME_MS = 2.0f;
constexpr float VELOCITY_MIN = 2.0f;
constexpr float VELOCITY_MAX = 10.0f;
constexpr unsigned ANT_SIZE_MIN = 1;
constexpr unsigned ANT_SIZE_MAX = 20;

// Helper function to get food pixel color based on ant and background colors
static uint32_t getFoodColor(uint32_t antColor, uint32_t backgroundColor) {
  if (antColor == WHITE)
    return (backgroundColor == YELLOW) ? GRAY : YELLOW;
  return (backgroundColor == WHITE) ? YELLOW : WHITE;
}

// Helper function to handle ant boundary wrapping or bouncing
static void handleBoundary(Ant& ant, float& position, bool gatherFood, bool atStart, unsigned long currentTime) {
  if (gatherFood) {
    // Bounce mode: reverse direction and update food status
    position = atStart ? 0.0f : 1.0f;
    ant.velocity = -ant.velocity;
    ant.lastBumpUpdate = currentTime;
    ant.position = position;
    ant.hasFood = atStart;  // Has food when leaving start, drops it at end
  } else {
    // Wrap mode: teleport to opposite end
    position = atStart ? 1.0f : 0.0f;
    ant.lastBumpUpdate = currentTime;
    ant.position = position;
  }
}

// Helper function to calculate ant color
static uint32_t getAntColor(int antIndex, int numAnts, bool usePalette) {
  if (usePalette)
    return SEGMENT.color_from_palette(antIndex * 255 / numAnts, false, (paletteBlend == 1 || paletteBlend == 3), 255);
  // Alternate between two colors for default palette
  return (antIndex % 3 == 1) ? SEGCOLOR(0) : SEGCOLOR(2);
}

// Helper function to render a single ant pixel with food handling
static void renderAntPixel(int pixelIndex, int pixelOffset, int antSize, const Ant& ant, uint32_t antColor, uint32_t backgroundColor, bool gatherFood) {
  bool isMovingBackward = (ant.velocity < 0);
  bool isFoodPixel = gatherFood && ant.hasFood && ((isMovingBackward && pixelOffset == 0) || (!isMovingBackward && pixelOffset == antSize - 1));
  if (isFoodPixel) {
    SEGMENT.setPixelColor(pixelIndex, getFoodColor(antColor, backgroundColor));
  } else {
    SEGMENT.setPixelColor(pixelIndex, antColor);
  }
}

static void mode_ants(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;

  // Allocate memory for ant data
  uint32_t backgroundColor = SEGCOLOR(1);
  unsigned dataSize = sizeof(Ant) * MAX_ANTS;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC;  // Allocation failed

  Ant* ants = reinterpret_cast<Ant*>(SEGENV.data);

  // Extract configuration from segment settings
  unsigned numAnts = min(1 + (SEGLEN * SEGMENT.intensity >> 12), MAX_ANTS);
  bool gatherFood = SEGMENT.check1;
  bool SmearMode = SEGMENT.check2;
  bool passBy = SEGMENT.check3 || gatherFood;  // global no‑collision when gathering food is enabled
  unsigned antSize = map(SEGMENT.custom1, 0, 255, ANT_SIZE_MIN, ANT_SIZE_MAX) + (gatherFood ? 1 : 0);

  // Initialize ants on first call
  if (SEGENV.call == 0) {
    int confusedAntIndex = hw_random(0, numAnts);   // the first random ant to go backwards

    for (int i = 0; i < MAX_ANTS; i++) {
      ants[i].lastBumpUpdate = strip.now;

      // Random velocity
      float velocity = VELOCITY_MIN + (VELOCITY_MAX - VELOCITY_MIN) * hw_random16(1000, 5000) / 5000.0f;
      // One random ant moves in opposite direction
      ants[i].velocity = (i == confusedAntIndex) ? -velocity : velocity;
      // Random starting position (0.0 to 1.0)
      ants[i].position = hw_random16(0, 10000) / 10000.0f;
      // Ants don't have food yet
      ants[i].hasFood = false;
    }
  }

  // Calculate time conversion factor based on speed slider
  float timeConversionFactor = float(scale8(8, 255 - SEGMENT.speed) + 1) * 20000.0f;

  // Clear background if not in Smear mode
  if (!SmearMode) SEGMENT.fill(backgroundColor);

  // Update and render each ant
  for (int i = 0; i < numAnts; i++) {
    float timeSinceLastUpdate = float(int(strip.now - ants[i].lastBumpUpdate)) / timeConversionFactor;
    float newPosition = ants[i].position + ants[i].velocity * timeSinceLastUpdate;

    // Reset ants that wandered too far off-track (e.g., after intensity change)
    if (newPosition < -0.5f || newPosition > 1.5f) {
      newPosition = ants[i].position = hw_random16(0, 10000) / 10000.0f;
      ants[i].lastBumpUpdate = strip.now;
    }

    // Handle boundary conditions (bounce or wrap)
    if (newPosition <= 0.0f && ants[i].velocity < 0.0f) {
      handleBoundary(ants[i], newPosition, gatherFood, true, strip.now);
    } else if (newPosition >= 1.0f && ants[i].velocity > 0.0f) {
      handleBoundary(ants[i], newPosition, gatherFood, false, strip.now);
    }

    // Handle collisions between ants (if not passing by)
    if (!passBy) {
      for (int j = i + 1; j < numAnts; j++) {
        if (fabsf(ants[j].velocity - ants[i].velocity) < 0.001f) continue;  // Moving in same direction at same speed; avoids tiny denominators

        // Calculate collision time using physics -  collisionTime formula adapted from rolling_balls
        float timeOffset = float(int(ants[j].lastBumpUpdate - ants[i].lastBumpUpdate));
        float collisionTime = (timeConversionFactor * (ants[i].position - ants[j].position) + ants[i].velocity * timeOffset) / (ants[j].velocity - ants[i].velocity);

        // Check if collision occurred in valid time window
        float timeSinceJ = float(int(strip.now - ants[j].lastBumpUpdate));
        if (collisionTime > MIN_COLLISION_TIME_MS && collisionTime < timeSinceJ) {
          // Update positions to collision point
          float adjustedTime = (collisionTime + float(int(ants[j].lastBumpUpdate - ants[i].lastBumpUpdate))) / timeConversionFactor;
          ants[i].position += ants[i].velocity * adjustedTime;
          ants[j].position = ants[i].position;

          // Update collision time
          unsigned long collisionMoment = static_cast<unsigned long>(collisionTime + 0.5f) + ants[j].lastBumpUpdate;
          ants[i].lastBumpUpdate = collisionMoment;
          ants[j].lastBumpUpdate = collisionMoment;

          // Reverse the ant with greater speed magnitude
          if (fabsf(ants[i].velocity) > fabsf(ants[j].velocity)) {
            ants[i].velocity = -ants[i].velocity;
          } else {
            ants[j].velocity = -ants[j].velocity;
          }

          // Recalculate position after collision
          newPosition = ants[i].position + ants[i].velocity * float(int(strip.now - ants[i].lastBumpUpdate)) / timeConversionFactor;
        }
      }
    }

    // Clamp position to valid range
    newPosition = constrain(newPosition, 0.0f, 1.0f);
    unsigned pixelPosition = roundf(newPosition * (SEGLEN - 1));

    // Determine ant color
    uint32_t antColor = getAntColor(i, numAnts, SEGMENT.palette != 0);

    // Render ant pixels
    for (int pixelOffset = 0; pixelOffset < antSize; pixelOffset++) {
      unsigned currentPixel = pixelPosition + pixelOffset;
      if (currentPixel >= SEGLEN) break;
      renderAntPixel(currentPixel, pixelOffset, antSize, ants[i], antColor, backgroundColor, gatherFood);
    }

    // Update ant state
    ants[i].lastBumpUpdate = strip.now;
    ants[i].position = newPosition;
  }

  SEGMENT.blur(SEGMENT.custom2>>1);
}
static const char _data_FX_MODE_ANTS[] PROGMEM = "Ants@Ant speed,# of ants,Ant size,Blur,,Gathering food,Smear,Pass by;!,!,!;!;1;sx=192,ix=255,c1=32,c2=0,o1=1,o3=1";

/*
/  Perlinscape effect - a Perlin noise Landscape
*   Created by stepko as part of Stepko Land on soulmatelights.com
*   Adapted to WLED by Bob Loeffler with additional features (and help from Claude)
*   First slider is for speed/movement
*   Second slider is for zooming in/out (Perlin scaling)
*   Third slider is the X multiplier
*   Fourth slider is the Y multiplier
*   Fifth slider is the rotation speed (0 = do not rotate)
*   Check1 will randomize the horizontal and vertical directions (8 possible directions controlled by aux1)
*/
static void mode_2D_perlinscape(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC;
  const uint16_t width = SEG_W;
  const uint16_t height = SEG_H;
  if (!SEGENV.allocateData(5 * sizeof(int32_t) + sizeof(uint32_t))) FX_FALLBACK_STATIC;

  uint32_t speedMult = map(SEGMENT.speed, 0, 255, 1, 30);
  uint32_t t = strip.now / 10;
  uint8_t  Xmult = map(SEGMENT.custom1, 0, 255, 0, 64);
  uint8_t  Ymult = map(SEGMENT.custom2, 0, 255, 0, 64);

  int32_t &offX = *(reinterpret_cast<int32_t*>(SEGENV.data) + 0);
  int32_t &offY = *(reinterpret_cast<int32_t*>(SEGENV.data) + 1);
  int32_t &stepX = *(reinterpret_cast<int32_t*>(SEGENV.data) + 2);
  int32_t &stepY = *(reinterpret_cast<int32_t*>(SEGENV.data) + 3);
  int32_t &angle = *(reinterpret_cast<int32_t*>(SEGENV.data) + 4);
  uint32_t &prevT = *(reinterpret_cast<uint32_t*>(reinterpret_cast<int32_t*>(SEGENV.data) + 5));

  if (SEGENV.call == 0) {
    SEGENV.aux0 = hw_random16(5000, 10000);
    SEGENV.aux1 = 0;
    offX  = 0;
    offY  = 0;
    stepX = 256;   // 1.0 in Q8
    stepY = 256;   // 1.0 in Q8
    angle = 0;
    prevT = t;
  }

  // change direction
  if (SEGMENT.check1 && (strip.now - SEGENV.step > SEGENV.aux0)) {
    SEGENV.aux0 = hw_random16(5000, 10000);
    SEGENV.aux1 = hw_random8(8);  // random direction
    SEGENV.step = strip.now;
  }

  // direction lookup table {targetX, targetY} in Q8 format
  static const int16_t direction[8][2] = {
    {   0, -256}, // down
    { 256, -256}, // down-left
    { 256,    0}, // left
    { 256,  256}, // up-left
    {   0,  256}, // up
    {-256,  256}, // up-right
    {-256,    0}, // right
    {-256, -256}, // down-right
  };

  int16_t targetX = direction[SEGENV.aux1][0];
  int16_t targetY = direction[SEGENV.aux1][1];

  stepX += ((targetX - stepX) * 13) >> 8;
  stepY += ((targetY - stepY) * 13) >> 8;

  // dt in raw milliseconds
  uint32_t udt = strip.now - prevT;
  int32_t dt = (udt > 500) ? 0 : (int32_t)udt;
  offX += (stepX * dt * speedMult) >> 14;
  offY += (stepY * dt * speedMult) >> 14;
  prevT = strip.now;

  int32_t tX = static_cast<int32_t>(static_cast<uint16_t>(offX) << 1U);
  int32_t tY = static_cast<int32_t>(static_cast<uint16_t>(offY) << 1U);

  // Rotation — cos16/sin16 return Q15 (-32768..32767 = -1.0..1.0)
  int32_t cosA = 1024;  // Q10: 1.0 = 1024
  int32_t sinA = 0;

  // rotate if rotation speed slider is not 0
  if (SEGMENT.custom3 > 0) {
    int32_t dirOffset = 0;

    if (!SEGMENT.check1) {
      // rotation in one direction
      angle = ((angle + (int32_t)SEGMENT.custom3 * dt) & 0xFFFF);
    } else {
      // rotation on direction change
      float moveAngle = atan2f((float)stepY, (float)stepX);
      dirOffset = (int32_t)(moveAngle * 32768.0f / (float)M_PI);
      int8_t rotDir = (stepX >= 0) ? 1 : -1;  // clockwise vs counter-clockwise
      angle = ((angle + rotDir * (int32_t)SEGMENT.custom3 * dt) & 0xFFFF);
    }

    cosA = cos16_t((uint16_t)(angle + dirOffset)) >> 5;
    sinA = sin16_t((uint16_t)(angle + dirOffset)) >> 5;
  }

  // Fixed offsets to spread the three Perlin calls into different color regions (300 just looks good)
  constexpr uint16_t colorOffX = 300, colorOffY = 300;

  // Center in Q8 (avoids 0.5 fractions)
  int32_t cx256 = (int32_t)width  * 128;
  int32_t cy256 = (int32_t)height * 128;

  // scale: map intensity 0-255 -> 10-200, then store as Q8 (divide by 100 baked in)
  int32_t scale_q8 = (int32_t)map(SEGMENT.intensity, 0, 255, 10, 200) * 256 / 100;

  for (uint16_t x = 0; x < width; x++) {
    for (uint16_t y = 0; y < height; y++) {
      // (x - cx) and (y - cy) in Q8
      int32_t dx256 = (int32_t)x * 256 - cx256;
      int32_t dy256 = (int32_t)y * 256 - cy256;

      // Rotation in Q8: cosA/sinA are Q10, dx/dy are Q8
      // cosA*dx >> 10 = Q8 result; add cx256 to re-center
      int32_t rx256 = ((cosA * dx256 - sinA * dy256) >> 10) + cx256;
      int32_t ry256 = ((sinA * dx256 + cosA * dy256) >> 10) + cy256;

      // scaled_x = rx * Xmult * scale
      // rx256 is Q8, scale_q8 is Q8 => product is Q16, >> 16 gives integer
      int32_t scaled_x = int32_t((int64_t(rx256) * Xmult * scale_q8) >> 16);
      int32_t scaled_y = int32_t((int64_t(ry256) * Ymult * scale_q8) >> 16);

      if (SEGMENT.palette == 0) {
        SEGMENT.setPixelColorXY(x, y, perlin8(scaled_x + tX, scaled_y + tY, t), perlin8(scaled_x + tX, scaled_y + tY + colorOffY), perlin8(scaled_x + tX + colorOffX, scaled_y + tY));
      } else {
        uint8_t paletteIndex = perlin8(scaled_x + tX, scaled_y + tY, t);
        uint8_t brightness = perlin8(scaled_x + tX + colorOffX, scaled_y + tY + colorOffY);
        SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(paletteIndex, false, PALETTE_SOLID_WRAP, brightness));
      }
    }
  }
}
static const char _data_FX_MODE_2D_PERLINSCAPE[] PROGMEM = "Perlinscape@!,Zoom (In/Out),X multiplier,Y multiplier,Rotation speed,Random direction;;!;2;c3=0,o1=1,pal=0";


/*
 * Dissolve Plus
 *   Modifications to original Dissolve effect by Bob Loeffler
 *   slider 1 is for the delay interval between dissolving and filling
 *   slider 2 is for the dissolving speed
 *   slider 3 is for the filling speed
 *   slider 4 is for the delay when only one LED is lit and when in lastOne mode (not used if Last One checkbox is not selected)
 *     If set to max value (255), the effect will not redraw any LEDs, so this can be used with a playlist and physical button to,
 *     for example, restart the animation by unchecking checkbox 3 in a preset and then checking it again with another preset.
 *     This was requested in https://github.com/wled/WLED/issues/1044
 *   slider 5 is for the rate at which the LEDs will fade away (if set to 0, they will immediately change to the background color; this is the original Dissolve FX rate)
 *   checkbox 1 is to select random colors
 *   checkbox 2 is to force it to wait until all LEDs have been completely filled or dissolved
 *   checkbox 3 is to select whether one last LED will stay lit (like a "last one standing" or "sole survivor")
 *   aux0: 3 packed values: phase/stage of dissolve/refill process, whether done dissolving/refilling, and previous value of lastOneMode
 *   aux1: random survivor pixel index
 */
#define DISSOLVE_PHASE          (SEGENV.aux0 & 0xFF)
#define DISSOLVE_DONE           ((SEGENV.aux0 >> 8) & 0x01)
#define DISSOLVE_PREV_LAST_ONE  ((SEGENV.aux0 >> 9) & 0x01)
#define SET_PHASE(p)            (SEGENV.aux0 = (SEGENV.aux0 & 0xFF00) | (p))
#define SET_DONE(d)             (SEGENV.aux0 = (SEGENV.aux0 & 0xFEFF) | ((d) << 8))
#define SET_PREV_LAST_ONE(d)    (SEGENV.aux0 = (SEGENV.aux0 & 0xFDFF) | ((d) << 9))

static void mode_dissolveplus(void) {
  unsigned dataSize = sizeof(uint32_t) * (SEGLEN + 1);
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);
  uint32_t& storedBg = pixels[SEGLEN];

  constexpr unsigned PHASE_FILL = 0;
  constexpr unsigned PHASE_DISSOLVE = 1;
  constexpr unsigned PHASE_FILL_SURVIVOR = 2;
  constexpr unsigned PHASE_DISSOLVE_SURVIVOR = 3;
  constexpr unsigned PHASE_PAUSE_SURVIVOR = 4;

  bool lastOneMode = SEGMENT.check3;

  if (SEGENV.call == 0) {
    for (unsigned i = 0; i < SEGLEN; i++) pixels[i] = SEGCOLOR(1);
    storedBg = SEGCOLOR(1);
    SET_PHASE(PHASE_DISSOLVE);
    SEGENV.aux1 = hw_random16(SEGLEN);
    SET_DONE(0);
    SET_PREV_LAST_ONE(lastOneMode ? 1 : 0);
  } else if (storedBg != SEGCOLOR(1)) {
    for (unsigned i = 0; i < SEGLEN; i++) {
      if (pixels[i] == storedBg) pixels[i] = SEGCOLOR(1);
    }
    storedBg = SEGCOLOR(1);
  }

  // Restart if lastOneMode changed to true
  if ((bool)DISSOLVE_PREV_LAST_ONE != lastOneMode) {
    if (lastOneMode) {
      SET_PHASE(PHASE_DISSOLVE);
      unsigned attempts = 0;
      do {
        SEGENV.aux1 = hw_random16(SEGLEN);
        attempts++;
      } while (pixels[SEGENV.aux1] == SEGCOLOR(1) && attempts < SEGLEN);
    } else {
      if (DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR) {
        SET_PHASE(PHASE_DISSOLVE);
      } else if (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR) {
        SET_PHASE(PHASE_FILL);      
      }
    }
    SET_DONE(0);
    SEGENV.step = 0;
    SET_PREV_LAST_ONE(lastOneMode ? 1 : 0);
  }

  // Phase 4: pause and keep only one pixel lit
  if (DISSOLVE_PHASE == PHASE_PAUSE_SURVIVOR) {
    uint16_t lastOneDelay = SEGMENT.custom2 << 1;
    if (lastOneDelay < 1) lastOneDelay = 1;
    bool freezeForever = lastOneMode && SEGMENT.custom2 == 255;
    if (freezeForever) {
      SEGENV.step++;
      return;
    }
    if (SEGENV.step >= lastOneDelay) {
      SEGENV.step = 0;
      SET_PHASE(PHASE_FILL_SURVIVOR);
      SET_DONE(0);
    } else {
      SEGENV.step++;
    }
    for (unsigned i = 0; i < SEGLEN; i++)
      SEGMENT.setPixelColor(i, pixels[i]);
    return;
  }

  bool filling = (DISSOLVE_PHASE == PHASE_FILL || DISSOLVE_PHASE == PHASE_FILL_SURVIVOR);
  bool forceComplete = lastOneMode && (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR || DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR);

  for (unsigned j = 0; j <= SEGLEN / 15; j++) {
    if (hw_random8() <= (filling ? SEGMENT.custom1 : SEGMENT.intensity)) { // set the fill or dissolve speed
      for (size_t times = 0; times < 10; times++) { //attempt to spawn a new pixel 10 times
        unsigned i = hw_random16(SEGLEN);
        if (lastOneMode && DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR && i == SEGENV.aux1) continue;

        if (filling) { // fill with primary/palette color
          if (pixels[i] == storedBg) {
            uint32_t c;
            if (SEGMENT.check1) {
              uint8_t pId = SEGMENT.palette;
              c = (pId == 0) ? SEGMENT.color_wheel(hw_random8()) : SEGMENT.color_from_palette(hw_random16(SEGLEN), true, PALETTE_SOLID_WRAP, 0);
              if (c == SEGCOLOR(1)) c ^= 0x00000001;  // flip the last bit to make sure it is slightly different than the background color
              pixels[i] = c;
            } else {
              c = SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0);
              if (c == SEGCOLOR(1)) c ^= 0x00000001;
              pixels[i] = c;
            }
            break;
          }
        } else {  //dissolve to secondary/background color
          if (pixels[i] != storedBg) {
            uint8_t fadeRate = SEGENV.custom3;  // (slider values are 0 -> 31)
            if (fadeRate > 0) {  // fade progressively towards the background color by the fadeRate value
              uint32_t c = color_blend(pixels[i], SEGCOLOR(1), fadeRate << 2);
              pixels[i] = c;
            } else {  // quickly fade to the background color if 0 is selected on custom3 slider)
              pixels[i] = storedBg;
            }
            break;
          }
        }
      }
    }
  }

  if (lastOneMode && (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR || DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR)) {
    if (pixels[SEGENV.aux1] == SEGCOLOR(1)) {
      uint32_t c;
      if (SEGMENT.check1) {
        uint8_t pId = SEGMENT.palette;
        c = (pId == 0) ? SEGMENT.color_wheel(hw_random8()) : SEGMENT.color_from_palette(hw_random16(SEGLEN), true, PALETTE_SOLID_WRAP, 0);
      } else {
        c = SEGMENT.color_from_palette(SEGENV.aux1, true, PALETTE_SOLID_WRAP, 0);
      }
      if (c == SEGCOLOR(1)) c ^= 0x00000001;
      pixels[SEGENV.aux1] = c;
    }
  }

  unsigned incompletePixels = 0;
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, pixels[i]); // fix for #4401
    if (SEGMENT.check2 || forceComplete) {
      if (lastOneMode && DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR && i == SEGENV.aux1) continue;
      if (filling) {
        if (pixels[i] == storedBg) incompletePixels++;
      } else {
        if (pixels[i] != storedBg) incompletePixels++;
      }
    }
  }

  if ((SEGMENT.check2 || forceComplete) && incompletePixels == 0 && !DISSOLVE_DONE) {
    SET_DONE(1);
    SEGENV.step = 0;
  }

  bool stepReady = (DISSOLVE_DONE || (!SEGMENT.check2 && !forceComplete)) && SEGENV.step > (255 - SEGMENT.speed) + 15U;

  if (stepReady) {
    SEGENV.step = 0;
    SET_DONE(0);
    if (!lastOneMode) {
      SET_PHASE(DISSOLVE_PHASE == PHASE_FILL ? PHASE_DISSOLVE : PHASE_FILL);
    } else {
      switch (DISSOLVE_PHASE) {
        case PHASE_FILL: SET_PHASE(PHASE_DISSOLVE); break;
        case PHASE_DISSOLVE: SET_PHASE(PHASE_FILL_SURVIVOR); break;
        case PHASE_FILL_SURVIVOR: {
          unsigned attempts = 0;
          do {
            SEGENV.aux1 = hw_random16(SEGLEN);
            attempts++;
          } while (pixels[SEGENV.aux1] == SEGCOLOR(1) && attempts < SEGLEN);
          SET_PHASE(PHASE_DISSOLVE_SURVIVOR);
          break;
        }
        case PHASE_DISSOLVE_SURVIVOR: SET_PHASE(PHASE_PAUSE_SURVIVOR); break;
        case PHASE_PAUSE_SURVIVOR: SET_PHASE(PHASE_FILL_SURVIVOR); break;
      }
    }
  } else {
    SEGENV.step++;
  }
}
#undef DISSOLVE_PHASE
#undef DISSOLVE_DONE
#undef DISSOLVE_PREV_LAST_ONE
#undef SET_PHASE
#undef SET_DONE
#undef SET_PREV_LAST_ONE

static const char _data_FX_MODE_DISSOLVEPLUS[] PROGMEM = "Dissolve Plus@Repeat speed,Dissolve speed,Fill speed,Last one delay,Fade rate,Random,Complete,Last one;!,!;!;;o2=1";


// AI: below section was generated by an AI
/*
 * Jack-o-Lantern (2D, optionally audio reactive)
 *   A carved pumpkin with a flickering candle inside and an animated mouth.
 *   The pumpkin is drawn procedurally (no bitmap), so it scales to any matrix size. It is recognizable from about 16x16.
 *   All shapes are defined in normalized coordinates where the pumpkin body is the unit circle
 *   (Q8: 256 = 1.0, v grows downwards).
 *   Pixels are supersampled (up to 4x4 samples) so that edges and the moving mouth look smooth on small matrices.
 *   Audio: only real AudioReactive data is used (no sound simulation). When AudioReactive is not available, or when it
 *   stays silent for a few seconds (e.g. no microphone connected), the mouth runs its own animation.
 *   First slider (speed) sets the speed of the mouth animation when there is no sound
 *   Second slider (intensity) sets the strength of the candle flicker
 *   Third slider (custom1) sets how much candle light shines through the pumpkin skin
 *   Fourth slider (custom2) sets the audio sensitivity
 *   Checkbox 1 selects a steady "chomp" instead of random "talking" when there is no sound
 *   Checkbox 2 keeps the mouth animating in silence. If unchecked, the mouth stays shut until sound is heard
 *   (only when AudioReactive is enabled)
 *   Checkbox 3 uses the segment colors (1: pumpkin, 2: candle light, 3: stem) instead of the built-in colors
 */

// geometry in normalized coordinates (Q8, pumpkin body = unit circle)
constexpr int32_t  JACK_BODY_ASPECT        = 294;      // body width/height ratio (Q8, 1.15 = slightly squat)
constexpr int32_t  JACK_STEM_BASE          = -200;     // stem starts inside the top of the body
constexpr int32_t  JACK_STEM_HALF_W        = 32;
constexpr int32_t  JACK_STEM_LEAN          = 40;       // horizontal lean of the stem per unit of height (Q8)
constexpr int32_t  JACK_EYE_X              = 100;      // horizontal distance of the eye centers from the middle
constexpr int32_t  JACK_EYE_TOP            = -150;     // eyes are triangles pointing up
constexpr int32_t  JACK_EYE_BOTTOM         = -40;
constexpr int32_t  JACK_EYE_HALF_W         = 58;
constexpr int32_t  JACK_NOSE_TOP           = -25;
constexpr int32_t  JACK_NOSE_BOTTOM        = 55;
constexpr int32_t  JACK_NOSE_HALF_W        = 34;
constexpr int32_t  JACK_MOUTH_HALF_W       = 180;
constexpr int32_t  JACK_MOUTH_TOP          = 70;       // upper edge of the mouth at its corners
constexpr int32_t  JACK_MOUTH_SMILE        = 35;       // how much lower the upper edge is in the middle
constexpr int32_t  JACK_MOUTH_SHUT         = 40;       // mouth height in the middle when closed
constexpr int32_t  JACK_MOUTH_OPEN         = 80;       // additional mouth height when fully open
constexpr int32_t  JACK_TOOTH_X            = 75;       // horizontal distance of the two upper teeth from the middle
constexpr int32_t  JACK_TOOTH_HALF_W       = 22;
constexpr int32_t  JACK_TOOTH_LEN          = 115;      // tooth length relative to the local mouth height (Q8)
constexpr int32_t  JACK_FLAME_V            = 110;      // vertical position of the candle flame
// shading and colors
constexpr int32_t  JACK_FLAME_FALLOFF      = 50;       // how fast candle light fades with distance from the flame
constexpr int32_t  JACK_RIM_DARKEN         = 110;      // darkening of the skin towards the outline
constexpr uint8_t  JACK_RIB_DEPTH          = 100;      // darkening of the skin between the lobes
constexpr uint8_t  JACK_SKIN_AMBIENT       = 85;       // skin brightness without any candle light shining through
constexpr uint32_t JACK_SKIN_COLOR         = 0xFF6000;
constexpr uint32_t JACK_STEM_COLOR         = 0x3A7A16;
constexpr uint32_t JACK_FLAME_BRIGHT       = 0xFFD848;
constexpr uint32_t JACK_FLAME_DIM          = 0xFF8410;
// animation timing
constexpr uint32_t JACK_MAX_DT             = 100;      // ms, limits jumps after pauses or time base changes
constexpr uint32_t JACK_MOUTH_RATE_MIN     = 64;       // mouth animation phase increment per ms (Q8) at speed 0
constexpr uint32_t JACK_MOUTH_RATE_STEP    = 3;        // additional phase increment per ms for each speed step
constexpr uint32_t JACK_MOUTH_ATTACK       = 12;       // smoothing of the mouth opening per ms (Q8)
constexpr uint32_t JACK_MOUTH_RELEASE      = 4;        // smoothing of the mouth closing per ms (Q8)
constexpr uint8_t  JACK_CHOMP_REST         = 48;       // part of the chomp cycle where the mouth stays shut
constexpr uint8_t  JACK_TALK_PAUSE         = 100;      // talking pauses while the slow "sentence" noise is below this value
constexpr uint8_t  JACK_TALK_REST          = 100;      // syllable noise below this value keeps the mouth shut
constexpr uint8_t  JACK_FLARE_GAIN         = 160;      // candle flare from sound volume
constexpr uint32_t JACK_FLARE_DECAY        = 128;      // candle flare fade per ms (Q8), a full flare fades out in about 0.5s
// audio
constexpr float    JACK_SILENCE_LEVEL      = 2.0f;     // volume (0-255) below this value is silence
constexpr uint32_t JACK_SILENCE_TIMEOUT_MS = 3000;     // switch to the mouth animation after this much silence

enum JackMaterial : uint8_t { JACK_BACKGROUND, JACK_SKIN, JACK_STEM, JACK_LIGHT };

struct JackState {
  uint32_t lastFrame; // strip.now of the previous frame
  uint32_t lastSound; // strip.now when sound was last heard
  uint32_t phase;     // phase of the mouth animation (Q8)
  uint16_t mouthOpen; // smoothed mouth opening (0-65535)
  uint16_t flare;     // extra candle brightness from loud sounds (Q8, keeps fractional fading for any frame time)
};

/*
 * Returns what is visible at the normalized position (u,v): background, pumpkin skin, stem or candle light (carved face).
 * @param stemTop     upper end of the stem (normalized v)
 * @param mouthHeight current height of the mouth in its middle (normalized)
 */
static uint8_t jackMaterialAt(int32_t u, int32_t v, int32_t stemTop, int32_t mouthHeight) {
  // stem, leaning slightly to the right towards its top
  if (v < JACK_STEM_BASE && v >= stemTop) {
    int32_t lean = (JACK_STEM_BASE - v) * JACK_STEM_LEAN / 256;
    if (abs(u - lean) <= JACK_STEM_HALF_W) return JACK_STEM;
  }
  if (u * u + v * v > 65536) return JACK_BACKGROUND; // outside of the body
  int32_t au = abs(u); // the face is symmetric
  // eyes: triangles pointing up
  if (v >= JACK_EYE_TOP && v <= JACK_EYE_BOTTOM && abs(au - JACK_EYE_X) * (JACK_EYE_BOTTOM - JACK_EYE_TOP) <= JACK_EYE_HALF_W * (v - JACK_EYE_TOP)) return JACK_LIGHT;
  // nose: small triangle pointing up
  if (v >= JACK_NOSE_TOP && v <= JACK_NOSE_BOTTOM && au * (JACK_NOSE_BOTTOM - JACK_NOSE_TOP) <= JACK_NOSE_HALF_W * (v - JACK_NOSE_TOP)) return JACK_LIGHT;
  // mouth: smile-shaped slit that tapers towards the corners, its lower edge drops when the mouth opens
  if (au < JACK_MOUTH_HALF_W) {
    int32_t profile = 256 - au * au * 256 / (JACK_MOUTH_HALF_W * JACK_MOUTH_HALF_W); // 256 in the middle, 0 at the corners
    int32_t top = JACK_MOUTH_TOP + JACK_MOUTH_SMILE * profile / 256;
    int32_t height = mouthHeight * profile / 256;
    int32_t bottom = top + height;
    if (v >= top && v <= bottom) {
      int32_t tooth = height * JACK_TOOTH_LEN / 256;
      if (abs(au - JACK_TOOTH_X) < JACK_TOOTH_HALF_W && v < top + tooth) return JACK_SKIN; // two upper teeth
      if (au < JACK_TOOTH_HALF_W && v > bottom - tooth) return JACK_SKIN;                   // one lower tooth
      return JACK_LIGHT;
    }
  }
  return JACK_SKIN;
}

static void mode_2D_jackolantern(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up
  if (!SEGENV.allocateData(sizeof(JackState))) FX_FALLBACK_STATIC; // allocation failed
  JackState* state = reinterpret_cast<JackState*>(SEGENV.data);

  int cols = SEG_W;
  int rows = SEG_H;
  uint32_t now = strip.now;

  if (SEGENV.call == 0) {
    state->lastFrame = now;
    state->lastSound = now - JACK_SILENCE_TIMEOUT_MS; // start in silence until sound is heard
    state->phase = 0;
    state->mouthOpen = 0;
    state->flare = 0;
  }
  uint32_t dt = min(now - state->lastFrame, JACK_MAX_DT);
  state->lastFrame = now;

  // audio: use real AudioReactive data only, do not use simulated sound
  um_data_t *um_data;
  bool haveAudio = UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE);
  uint8_t volume = 0;
  bool peak = false;
  if (haveAudio) {
    float volumeSmth = *(float*)um_data->u_data[0];
    peak = *(uint8_t*)um_data->u_data[3];
    if (volumeSmth > JACK_SILENCE_LEVEL) state->lastSound = now;
    volume = constrain(int(volumeSmth * float(SEGMENT.custom2 + 16) / 128.0f), 0, 255); // sensitivity: x0.125 to x2.1
  }
  bool hearing = haveAudio && (now - state->lastSound < JACK_SILENCE_TIMEOUT_MS);

  // mouth: follow the sound, otherwise talk or chomp on its own
  uint8_t target = 0;
  if (hearing) {
    target = volume;
  } else if (!haveAudio || SEGMENT.check2) {
    state->phase += dt * (JACK_MOUTH_RATE_MIN + SEGMENT.speed * JACK_MOUTH_RATE_STEP);
    if (SEGMENT.check1) {
      target = qsub8(sin8_t(uint8_t(state->phase >> 10)), JACK_CHOMP_REST) * 255 / (255 - JACK_CHOMP_REST);
    } else {
      // syllables from fast noise, pauses between "sentences" from slow noise
      // (perlin noise is periodic in 16 bit, so the casts wrap seamlessly)
      uint8_t sentence = perlin8(uint16_t(state->phase >> 11));
      uint8_t syllable = perlin8(uint16_t(state->phase >> 8));
      if (sentence >= JACK_TALK_PAUSE) target = min(qsub8(syllable, JACK_TALK_REST) * 2, 255);
    }
  }
  int32_t diff = (int32_t(target) << 8) - state->mouthOpen;
  int32_t alpha = min(dt * (diff > 0 ? JACK_MOUTH_ATTACK : JACK_MOUTH_RELEASE), uint32_t(256));
  state->mouthOpen += diff * alpha / 256;
  int32_t mouthHeight = JACK_MOUTH_SHUT + (state->mouthOpen >> 8) * JACK_MOUTH_OPEN / 255;

  // candle: two octaves of noise, intensity sets the flicker depth, loud sounds make it flare
  uint8_t fastNoise = perlin8(uint16_t(now << 1));
  uint8_t slowNoise = perlin8(uint16_t((now >> 1) + 0x8000));
  uint8_t level = 255 - scale8(255 - ((fastNoise * 3 + slowNoise) >> 2), SEGMENT.intensity);
  uint32_t flareFade = dt * JACK_FLARE_DECAY;
  state->flare = (state->flare > flareFade) ? state->flare - flareFade : 0;
  if (hearing) {
    state->flare = max(state->flare, uint16_t(scale8(volume, JACK_FLARE_GAIN) << 8));
    if (peak) state->flare = 255 << 8;
  }
  level += scale8(255 - level, state->flare >> 8);
  int32_t flameU = (int32_t(slowNoise) - 128) * SEGMENT.intensity / 512; // the flame sways sideways
  uint8_t skinBri = JACK_SKIN_AMBIENT + scale8(255 - JACK_SKIN_AMBIENT, scale8(level, SEGMENT.custom1));

  bool customColors = SEGMENT.check3;
  uint32_t skinColor = customColors ? SEGCOLOR(0) : JACK_SKIN_COLOR;
  uint32_t lightColor = customColors ? SEGCOLOR(1) : JACK_FLAME_BRIGHT;
  uint32_t dimColor = customColors ? SEGCOLOR(1) : JACK_FLAME_DIM;
  uint32_t stemColor = customColors ? SEGCOLOR(2) : JACK_STEM_COLOR;

  // size and position of the pumpkin (Q8 pixels): leave 1/8 of the height for the stem, keep the body aspect ratio
  int32_t ry = rows * 112;
  int32_t rx = cols * 128;
  if (rx * 256 > ry * JACK_BODY_ASPECT) {
    rx = ry * JACK_BODY_ASPECT / 256; // wide matrix: limit the width
  } else {
    ry = rx * 256 / JACK_BODY_ASPECT; // square or tall matrix: limit the height
  }
  int32_t stemH = ry * 2 / 7;
  int32_t top = (rows * 256 - 2 * ry - stemH) / 2; // center vertically
  int32_t cx = cols * 128;
  int32_t cy = top + stemH + ry;
  int32_t invRx = (1 << 24) / rx; // pixel (Q8) to normalized (Q8) conversion factors (Q16)
  int32_t invRy = (1 << 24) / ry;
  int32_t stemTop = -256 - stemH * 256 / ry;
  unsigned lobes = (rx >= 6 * 256) ? 5 : 3; // fewer lobes on small matrices to keep the ribs visible

  // supersampling: keep the number of samples per frame roughly constant
  unsigned pixelCount = cols * rows;
  unsigned ss = (pixelCount <= 400) ? 4 : (pixelCount <= 1600) ? 2 : 1; // samples per axis
  unsigned samples = ss * ss;
  int32_t subU[4], subV[4];
  for (unsigned i = 0; i < ss; i++) {
    int32_t offset = int32_t((2 * i + 1) * 128 / ss) - 128; // sample position relative to the pixel center (Q8 pixels)
    subU[i] = offset * invRx / 65536;
    subV[i] = offset * invRy / 65536;
  }

  // only the bounding box of the pumpkin needs to be rendered
  int yStart = top / 256;
  int yEnd = min(rows - 1, int((top + 2 * ry + stemH) / 256));
  int xStart = (cx - rx) / 256;
  int xEnd = min(cols - 1, int((cx + rx) / 256));

  SEGMENT.fill(BLACK);
  for (int y = yStart; y <= yEnd; y++) {
    int32_t vc = (y * 256 + 128 - cy) * invRy / 65536;
    // half width of the body in this row, used to bend the ribs around the body
    int32_t rowHalf = max(int32_t(sqrt32_bw(max(int32_t(0), 65536 - vc * vc))), int32_t(16));
    int32_t rowInv = 65536 / rowHalf;
    for (int x = xStart; x <= xEnd; x++) {
      int32_t uc = (x * 256 + 128 - cx) * invRx / 65536;
      unsigned nSkin = 0, nStem = 0, nLight = 0;
      for (unsigned j = 0; j < ss; j++) {
        for (unsigned i = 0; i < ss; i++) {
          switch (jackMaterialAt(uc + subU[i], vc + subV[j], stemTop, mouthHeight)) {
            case JACK_SKIN:  nSkin++;  break;
            case JACK_STEM:  nStem++;  break;
            case JACK_LIGHT: nLight++; break;
            default: break;
          }
        }
      }
      if (nSkin + nStem + nLight == 0) continue; // background

      // average color of the samples that are not carved out (skin, stem and background)
      uint32_t r = 0, g = 0, b = 0, w = 0;
      const auto addColor = [&](uint32_t c, unsigned n) { r += R(c) * n; g += G(c) * n; b += B(c) * n; w += W(c) * n; };
      if (nSkin) {
        int32_t d2 = min(uc * uc + vc * vc, int32_t(65536));
        uint8_t rim = 255 - d2 * JACK_RIM_DARKEN / 65536;
        int32_t lobeU = constrain(uc * rowInv / 256, int32_t(-256), int32_t(256)); // position across the curved surface
        unsigned lobePos = ((lobeU + 256) * lobes) & 511;                          // position within a lobe
        uint8_t bump = (sin8_t(lobePos >> 2) - 128) * 2;                           // half sine wave: 0 at the ribs, 254 in the middle of a lobe
        uint8_t ribs = 255 - scale8(JACK_RIB_DEPTH, 255 - bump);
        addColor(color_fade(skinColor, scale8(scale8(rim, ribs), skinBri)), nSkin);
      }
      if (nStem) addColor(stemColor, nStem);
      unsigned nOther = samples - nLight;
      uint32_t color = nOther ? RGBW32(r / nOther, g / nOther, b / nOther, w / nOther) : BLACK;
      if (nLight) {
        int32_t du = uc - flameU;
        int32_t dv = vc - JACK_FLAME_V;
        uint8_t falloff = min((du * du + dv * dv) * JACK_FLAME_FALLOFF / 65536, int32_t(255));
        uint8_t bri = scale8(level, 255 - falloff);
        uint32_t light = color_fade(color_blend(dimColor, lightColor, bri), bri);
        // the carved face glows: a pixel that is half covered is already fully lit, keeps small faces readable
        color = color_blend(color, light, min(nLight * 510 / samples, 255u));
      }
      SEGMENT.setPixelColorXY(x, y, color);
    }
  }
}
static const char _data_FX_MODE_2D_JACKOLANTERN[] PROGMEM = "Jack-o-Lantern@Mouth speed,Flicker,Glow,Sensitivity,,Chomp,Animate in silence,Custom colors;Pumpkin,Light,Stem;;2v;sx=96,ix=128,c1=96,c2=128,o2=1";
// AI: end


// AI: below section was generated by an AI
// ============================================================================
// Pure-Integer 2D Navier-Stokes Fluid Engine + 12 WLED 2D Effects
// Zero floats, fast collocated Euler + Gauss-Seidel solver with SWAR dye step
// ============================================================================

// ---- Compile-Time Tuning Knobs ----
#ifndef NS_ITERS
  #define NS_ITERS   8   // Gauss-Seidel pressure projection iterations
#endif
#ifndef NS_VEL_DIV
  #define NS_VEL_DIV 0   // 0 = Auto (1/2/4/8 for maxDim <= 16/64/128/256)
#endif

static constexpr int16_t NS_VMAX = 1400; // High-shear additive velocity cap
static constexpr int32_t NS_BASE_VEL_Q8 = 640;

// ---- Pure-Integer Helpers (Zero FPU, Zero REM/DIV in Hot Loops) ----
static inline int32_t nsClamp(int32_t v, int32_t lo, int32_t hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
static inline int32_t nsMin(int32_t a, int32_t b) { return a < b ? a : b; }
static inline int32_t nsMax(int32_t a, int32_t b) { return a > b ? a : b; }
static inline int32_t nsAbs(int32_t v) { return v < 0 ? -v : v; }

static inline int32_t nsWrapIdx(int32_t v, int32_t maxVal) {
  while (v < 0) v += maxVal;
  while (v >= maxVal) v -= maxVal;
  return v;
}

// Expand 5-bit WLED custom3 slider (0..31) to full 8-bit range (0..255)
static inline uint8_t nsC3ToU8(uint8_t c3) {
  return (uint8_t)((c3 << 3) | (c3 >> 2));
}

// Signed [-128..+127] trig via WLED's sin8_t/cos8_t
static inline int32_t nsSinS8(uint8_t a) { return (int32_t)sin8_t(a) - 128; }
static inline int32_t nsCosS8(uint8_t a) { return (int32_t)cos8_t(a) - 128; }

static __attribute__((noinline)) uint32_t nsPal(uint8_t idx) {
  return SEGMENT.color_from_palette(idx, false, PALETTE_SOLID_WRAP, 0);
}

// ============================================================================
// COLLOCATED EULER + GAUSS-SEIDEL SOLVER ENGINE
// ============================================================================

struct NsBaseState {
  uint16_t allocW;
  uint16_t allocH;
  uint16_t colorPhaseQ8;
  uint16_t fadeAcc;
  uint16_t frame;
  int16_t  rhoMean;
};

struct NsContext {
  int16_t* u;
  int16_t* v;
  uint8_t* scratch; // Aliases (u0, v0) in vel step & dyeTmp in dye step
  int32_t  cols, rows, N;
  int32_t  simW, simH, SN;
  int32_t  minDim, dimScaleQ8, radScaleQ8;
  int32_t  stepX_Q16, stepY_Q16;
  int32_t  velScaleX_Q8, velScaleY_Q8;
  int32_t  dtQ8, velMagQ8, marginQ8, spanX, spanY;
  int32_t  gy, gR;
  uint8_t  dmode; // 0 = off, 1 = bright dye, 2 = blue-vs-red thermal
  bool     walls;
  bool     drift;
  bool     wrap;
  bool     justReset;
};

static bool nsInit(NsContext& ctx, size_t stateSize, bool drift, bool wrap) {
  if (!strip.isMatrix || !SEGMENT.is2D()) return false;
  int32_t W = SEG_W;
  int32_t H = SEG_H;
  if (W < 8 || H < 8 || W > 256 || H > 256) return false;

  int32_t maxD = nsMax(W, H);
  int32_t D = NS_VEL_DIV ? NS_VEL_DIV : (maxD <= 16 ? 1 : (maxD <= 64 ? 2 : (maxD <= 128 ? 4 : 8)));
  int32_t SW = nsClamp((W + (D >> 1)) / D, 4, W);
  int32_t SH = nsClamp((H + (D >> 1)) / D, 4, H);
  int32_t SN = SW * SH;
  int32_t N  = W * H;

  size_t stateAligned = (stateSize + 3u) & ~3u;
  size_t velBytes     = (size_t)SN * 2u * sizeof(int16_t);
  size_t dyeScratch   = (size_t)N * 3u;
  size_t scratchBytes = (velBytes > dyeScratch) ? velBytes : dyeScratch;
  size_t totalBytes   = stateAligned + velBytes + scratchBytes;
  if (totalBytes > 65535u) return false; // Segment::_dataLen is uint16_t

  bool fresh = (SEGENV.call == 0 || !SEGENV.data);
  if (!SEGENV.allocateData(totalBytes)) return false;

  NsBaseState* base = reinterpret_cast<NsBaseState*>(SEGENV.data);
  if (fresh || base->allocW != (uint16_t)W || base->allocH != (uint16_t)H) {
    memset(SEGENV.data, 0, totalBytes);
    base->allocW = (uint16_t)W;
    base->allocH = (uint16_t)H;
    SEGMENT.fill(BLACK);
    ctx.justReset = true;
  } else {
    ctx.justReset = false;
  }

  ctx.u       = reinterpret_cast<int16_t*>(SEGENV.data + stateAligned);
  ctx.v       = ctx.u + SN;
  ctx.scratch = SEGENV.data + stateAligned + velBytes;

  ctx.cols = W; ctx.rows = H; ctx.N = N;
  ctx.simW = SW; ctx.simH = SH; ctx.SN = SN;
  ctx.minDim     = nsMin(W, H);
  ctx.dimScaleQ8 = nsClamp((ctx.minDim << 8) / 32, 128, 2048);
  ctx.radScaleQ8 = nsClamp(ctx.dimScaleQ8, 166, 2048);

  ctx.stepX_Q16    = (SW << 16) / W;
  ctx.stepY_Q16    = (SH << 16) / H;
  ctx.velScaleX_Q8 = (W << 8) / SW;
  ctx.velScaleY_Q8 = (H << 8) / SH;

  ctx.velMagQ8 = (NS_BASE_VEL_Q8 * ctx.dimScaleQ8) >> 8;
  ctx.marginQ8 = nsClamp(ctx.minDim * 23, 384, ctx.minDim << 6);
  ctx.spanX    = nsClamp(((W - 1) << 8) - (ctx.marginQ8 << 1), 256, 65000);
  ctx.spanY    = nsClamp(((H - 1) << 8) - (ctx.marginQ8 << 1), 256, 65000);

  ctx.gy = 0; ctx.gR = 0;
  ctx.dmode = 0;
  ctx.wrap  = wrap;
  ctx.walls = SEGMENT.check1 && !wrap;
  ctx.drift = drift;
  ctx.dtQ8  = 128;
  return true;
}

// Quadratic time-dilation curve (dtQ8 = 10..128, ~13x range)
static int32_t nsStepSpeed(NsContext& ctx, NsBaseState* base, uint8_t sx) {
  int32_t s = sx;
  ctx.dtQ8 = 10 + (int32_t)(((uint32_t)s * s * 118) / 65025u);
  base->colorPhaseQ8 = (uint16_t)(base->colorPhaseQ8 + ((161 * ctx.dtQ8) >> 8));
  base->frame++;
  return ctx.dtQ8;
}

static inline int32_t nsSampleRho(int32_t lx, int32_t ly, uint8_t dm) {
  uint32_t c = SEGMENT.getPixelColorXY(lx, ly);
  int32_t r = R(c), g = G(c), b = B(c);
  if (dm == 1) {
    int32_t m = (r > g) ? (r > b ? r : b) : (g > b ? g : b);
    return m >> 1;
  }
  return (b - r) >> 1;
}


static inline int32_t nsDivRound(int32_t num, int32_t den) {
  int32_t half = den >> 1;
  return (num >= 0) ? ((num + half) / den) : ((num - half) / den);
}

static inline int32_t nsWrapStep(int32_t v, int32_t maxVal) {
  return (v < 0) ? (v + maxVal) : ((v >= maxVal) ? (v - maxVal) : v);
}

// Pure-integer Q8 source injection (additive velocity for high-shear curls + color_blend dye)
static void nsInjectQ8(const NsContext& ctx, int32_t gx8, int32_t gy8,
                       int32_t vx8, int32_t vy8, uint32_t col,
                       int32_t rad8, int32_t mix8) {
  int32_t simW = ctx.simW, simH = ctx.simH;
  int32_t cols = ctx.cols, rows = ctx.rows;
  bool wrap = ctx.wrap;
  int16_t* u = ctx.u;
  int16_t* v = ctx.v;

  if (col & 0x00FFFFFFu) {
    int32_t rRad8 = nsMax(128, rad8);
    int32_t R2 = (rRad8 * rRad8) >> 8;
    int32_t scaledMix = nsClamp((mix8 * (96 + ctx.dtQ8)) >> 8, 12, 255);
    int32_t x0 = (gx8 - rRad8) >> 8;
    int32_t x1 = (gx8 + rRad8 + 255) >> 8;
    int32_t y0 = (gy8 - rRad8) >> 8;
    int32_t y1 = (gy8 + rRad8 + 255) >> 8;
    if (!wrap) {
      x0 = nsMax(0, x0); x1 = nsMin(cols - 1, x1);
      y0 = nsMax(0, y0); y1 = nsMin(rows - 1, y1);
    }
    for (int32_t y = y0; y <= y1; y++) {
      int32_t dy8 = (y << 8) - gy8;
      int32_t dy2 = (dy8 * dy8) >> 8;
      int32_t wy = wrap ? nsWrapIdx(y, rows) : y;
      for (int32_t x = x0; x <= x1; x++) {
        int32_t dx8 = (x << 8) - gx8;
        int32_t d2 = ((dx8 * dx8) >> 8) + dy2;
        if (d2 >= R2) continue;
        int32_t f8 = ((R2 - d2) << 8) / R2;
        uint8_t m8 = (uint8_t)((f8 * scaledMix) >> 8);
        if (m8) {
          int32_t wx = wrap ? nsWrapIdx(x, cols) : x;
          SEGMENT.setPixelColorXY((int)wx, (int)wy, color_blend(SEGMENT.getPixelColorXY(wx, wy), col, m8));
        }
      }
    }
  }

  if (vx8 || vy8) {
    int32_t sx12 = ctx.stepX_Q16 >> 4;
    int32_t sy12 = ctx.stepY_Q16 >> 4;
    int32_t cx8 = (gx8 * sx12) >> 12;
    int32_t cy8 = (gy8 * sy12) >> 12;
    int32_t addU = (vx8 * sx12) >> 12;
    int32_t addV = (vy8 * sy12) >> 12;
    int32_t minS12 = nsMin(sx12, sy12);
    int32_t R8 = nsClamp((rad8 * minS12) >> 12, 256, 2048);
    int32_t R2 = (R8 * R8) >> 8;
    int32_t i0 = (cx8 - R8) >> 8;
    int32_t i1 = (cx8 + R8 + 255) >> 8;
    int32_t j0 = (cy8 - R8) >> 8;
    int32_t j1 = (cy8 + R8 + 255) >> 8;
    if (!wrap) {
      i0 = nsMax(0, i0); i1 = nsMin(simW - 1, i1);
      j0 = nsMax(0, j0); j1 = nsMin(simH - 1, j1);
    }
    for (int32_t j = j0; j <= j1; j++) {
      int32_t dy8 = (j << 8) - cy8;
      int32_t dy2 = (dy8 * dy8) >> 8;
      int32_t wj = wrap ? nsWrapIdx(j, simH) : j;
      int32_t row = wj * simW;
      for (int32_t i = i0; i <= i1; i++) {
        int32_t dx8 = (i << 8) - cx8;
        int32_t d2 = ((dx8 * dx8) >> 8) + dy2;
        if (d2 >= R2) continue;
        int32_t f8 = ((R2 - d2) << 8) / R2;
        int32_t wi = wrap ? nsWrapIdx(i, simW) : i;
        int32_t c = row + wi;
        u[c] = (int16_t)nsClamp(u[c] + ((addU * f8) >> 8), -NS_VMAX, NS_VMAX);
        v[c] = (int16_t)nsClamp(v[c] + ((addV * f8) >> 8), -NS_VMAX, NS_VMAX);
      }
    }
  }
}

static __attribute__((noinline)) void nsColClampEdges(int16_t* u, int16_t* v, int32_t simW, int32_t simH, bool isWall) {
  int32_t botRow = (simH - 1) * simW;
  for (int32_t x = 0; x < simW; x++) {
    if (isWall) {
      // Damp outward velocity at wall cells rather than hard-zeroing so dye reaches the outer 2 pixels on 2:1 grids
      if (v[x] < 0) v[x] >>= 1;
      if (v[botRow + x] > 0) v[botRow + x] >>= 1;
    } else {
      if (v[x] > 0) v[x] = 0;
      if (v[botRow + x] < 0) v[botRow + x] = 0;
    }
  }
  for (int32_t y = 0; y < simH; y++) {
    int32_t row = y * simW;
    if (isWall) {
      if (u[row] < 0) u[row] >>= 1;
      if (u[row + simW - 1] > 0) u[row + simW - 1] >>= 1;
    } else {
      if (u[row] > 0) u[row] = 0;
      if (u[row + simW - 1] < 0) u[row + simW - 1] = 0;
    }
  }
}

static __attribute__((noinline)) void nsColGsBorder(int16_t* p, const int16_t* div, int32_t simW, int32_t simH,
                                                    bool wrap, bool walls, int32_t x, int32_t y) {
  int32_t row = y * simW;
  int32_t idx = row + x;
  int32_t xm = wrap ? nsWrapStep(x - 1, simW) : (x - 1);
  int32_t xp = wrap ? nsWrapStep(x + 1, simW) : (x + 1);
  int32_t ym = wrap ? nsWrapStep(y - 1, simH) : (y - 1);
  int32_t yp = wrap ? nsWrapStep(y + 1, simH) : (y + 1);
  int32_t pSum = 0, count = 0;
  if (xm >= 0)   { pSum += p[row + xm]; count++; } else if (!walls) { count++; }
  if (xp < simW) { pSum += p[row + xp]; count++; } else if (!walls) { count++; }
  if (ym >= 0)   { pSum += p[ym * simW + x]; count++; } else if (!walls) { count++; }
  if (yp < simH) { pSum += p[yp * simW + x]; count++; } else if (!walls) { count++; }
  if (count == 4) p[idx] = (int16_t)nsClamp((div[idx] + pSum + 2) >> 2, -8192, 8192);
  else if (count > 0) p[idx] = (int16_t)nsClamp(nsDivRound(div[idx] + pSum, count), -8192, 8192);
}

static __attribute__((noinline)) WLED_O2_ATTR void nsColAdvectDye(const NsContext& ctx, uint8_t fadeDec) {
  int32_t cols = ctx.cols, rows = ctx.rows;
  int32_t simW = ctx.simW, simH = ctx.simH;
  bool wrap = ctx.wrap, walls = ctx.walls, open = !wrap && !walls;
  int32_t dtQ8 = ctx.dtQ8;
  const int16_t* u = ctx.u;
  const int16_t* v = ctx.v;
  uint8_t* dyeTmp = ctx.scratch;

  int32_t velScaleX_Q8 = ctx.velScaleX_Q8;
  int32_t velScaleY_Q8 = ctx.velScaleY_Q8;
  int32_t ledBoundX_Q8 = (cols - 1) << 8;
  int32_t ledBoundY_Q8 = (rows - 1) << 8;
  int32_t ledWrapModX  = cols << 8;
  int32_t ledWrapModY  = rows << 8;
  bool oneToOne = (simW == cols && simH == rows);
  int32_t stepX_Q16 = wrap ? ((simW << 16) / cols) : ((((simW - 1) << 16) + (cols - 2)) / (cols - 1));
  int32_t stepY_Q16 = wrap ? ((simH << 16) / rows) : ((((simH - 1) << 16) + (rows - 2)) / (rows - 1));

  int32_t syAccQ16 = 0;
  for (int32_t y = 0; y < rows; y++, syAccQ16 += stepY_Q16) {
    int32_t syQ8 = syAccQ16 >> 8;
    int32_t sy0 = syQ8 >> 8;
    int32_t sy1 = wrap ? ((sy0 + 1 >= simH) ? 0 : (sy0 + 1)) : ((sy0 + 1 < simH) ? (sy0 + 1) : (simH - 1));
    int32_t sfy = syQ8 & 255;
    int32_t sRow0 = sy0 * simW, sRow1 = sy1 * simW;
    int32_t ledRow = y * cols;

    int32_t sxAccQ16 = 0;
    for (int32_t x = 0; x < cols; x++, sxAccQ16 += stepX_Q16) {
      int32_t vxQ8, vyQ8;
      if (oneToOne) {
        int32_t sIdx = ledRow + x;
        vxQ8 = u[sIdx];
        vyQ8 = v[sIdx];
      } else {
        int32_t sxQ8 = sxAccQ16 >> 8;
        int32_t sx0 = sxQ8 >> 8;
        int32_t sx1 = wrap ? ((sx0 + 1 >= simW) ? 0 : (sx0 + 1)) : ((sx0 + 1 < simW) ? (sx0 + 1) : (simW - 1));
        int32_t sfx = sxQ8 & 255;
        int32_t uTop = u[sRow0 + sx0] + (((u[sRow0 + sx1] - u[sRow0 + sx0]) * sfx) >> 8);
        int32_t uBot = u[sRow1 + sx0] + (((u[sRow1 + sx1] - u[sRow1 + sx0]) * sfx) >> 8);
        int32_t vTop = v[sRow0 + sx0] + (((v[sRow0 + sx1] - v[sRow0 + sx0]) * sfx) >> 8);
        int32_t vBot = v[sRow1 + sx0] + (((v[sRow1 + sx1] - v[sRow1 + sx0]) * sfx) >> 8);
        vxQ8 = ((uTop + (((uBot - uTop) * sfy) >> 8)) * velScaleX_Q8) >> 8;
        vyQ8 = ((vTop + (((vBot - vTop) * sfy) >> 8)) * velScaleY_Q8) >> 8;
      }

      int32_t du = nsClamp((vxQ8 * dtQ8) >> 8, -640, 640);
      int32_t dv = nsClamp((vyQ8 * dtQ8) >> 8, -640, 640);
      int32_t bx = (x << 8) - du;
      int32_t by = (y << 8) - dv;
      uint8_t outR = 0, outG = 0, outB = 0;

      if (open && (bx < -128 || bx > ledBoundX_Q8 + 128 || by < -128 || by > ledBoundY_Q8 + 128)) {
        // Outflow leaves black
      } else {
        int32_t x0, y0, x1, y1;
        if (wrap) {
          bx = nsWrapIdx(bx, ledWrapModX);
          by = nsWrapIdx(by, ledWrapModY);
          x0 = bx >> 8; y0 = by >> 8;
          x1 = (x0 + 1 >= cols) ? 0 : (x0 + 1);
          y1 = (y0 + 1 >= rows) ? 0 : (y0 + 1);
        } else {
          bx = nsClamp(bx, 0, ledBoundX_Q8);
          by = nsClamp(by, 0, ledBoundY_Q8);
          x0 = bx >> 8; y0 = by >> 8;
          x1 = (x0 + 1 < cols) ? (x0 + 1) : (cols - 1);
          y1 = (y0 + 1 < rows) ? (y0 + 1) : (rows - 1);
        }
        uint32_t fx = (uint32_t)(bx & 255), fy = (uint32_t)(by & 255);
        uint32_t ifx = 256u - fx, ify = 256u - fy;
        uint32_t w00 = (ifx * ify) >> 8;
        uint32_t w10 = (fx  * ify) >> 8;
        uint32_t w01 = (ifx * fy)  >> 8;
        uint32_t w11 = 256u - w00 - w10 - w01;
        uint32_t c00 = SEGMENT.getPixelColorXY(x0, y0), c10 = SEGMENT.getPixelColorXY(x1, y0);
        uint32_t c01 = SEGMENT.getPixelColorXY(x0, y1), c11 = SEGMENT.getPixelColorXY(x1, y1);
        uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10
                      + (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11 + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t g  = (((c00 & 0x0000FF00u) * w00 + (c10 & 0x0000FF00u) * w10
                      + (c01 & 0x0000FF00u) * w01 + (c11 & 0x0000FF00u) * w11 + 0x00008000u) >> 16) & 0xFFu;
        outR = (uint8_t)(rb >> 16);
        outG = (uint8_t)g;
        outB = (uint8_t)rb;
        if (fadeDec) {
          outR = (outR > fadeDec) ? (uint8_t)(outR - fadeDec) : 0;
          outG = (outG > fadeDec) ? (uint8_t)(outG - fadeDec) : 0;
          outB = (outB > fadeDec) ? (uint8_t)(outB - fadeDec) : 0;
        }
      }
      uint8_t* dst = &dyeTmp[(ledRow + x) * 3];
      dst[0] = outR; dst[1] = outG; dst[2] = outB;
    }
  }
}

static void nsStepSolver(NsContext& ctx, NsBaseState* base, uint8_t c1, uint8_t c2) {
  int32_t cols = ctx.cols, rows = ctx.rows;
  int32_t simW = ctx.simW, simH = ctx.simH, simCells = ctx.SN;
  bool wrap = ctx.wrap, walls = ctx.walls, open = !wrap && !walls;
  int32_t dtQ8 = ctx.dtQ8;
  int16_t* u = ctx.u;
  int16_t* v = ctx.v;
  int16_t* u0 = reinterpret_cast<int16_t*>(ctx.scratch);
  int16_t* v0 = u0 + simCells;
  int16_t* curl = u0;
  int16_t* p = u0;
  int16_t* div = v0;
  uint8_t* dyeTmp = ctx.scratch;

  // 0. Optional buoyancy / radial gravity (used by Thermal Rift, Vortex Reactor, Rayleigh, Lava)
  if (ctx.dmode != 0 && (ctx.gy != 0 || ctx.gR != 0)) {
    int32_t rsum = 0;
    for (int32_t y = 0; y < simH; y++) {
      int32_t ly = nsClamp(((y * 2 + 1) * ctx.velScaleY_Q8) >> 9, 0, rows - 1);
      int32_t row = y * simW;
      for (int32_t x = 0; x < simW; x++) {
        int32_t lx = nsClamp(((x * 2 + 1) * ctx.velScaleX_Q8) >> 9, 0, cols - 1);
        int32_t rho = nsSampleRho(lx, ly, ctx.dmode);
        rsum += rho;
        int32_t dd = rho - base->rhoMean;
        int32_t ax = 0, ay = ctx.gy;
        if (ctx.gR) {
          int32_t rx = 2 * x + 1 - simW;
          int32_t ry = 2 * y + 1 - simH;
          int32_t aX = nsAbs(rx), aY = nsAbs(ry);
          int32_t mag = (aX > aY ? aX + (aY >> 1) : aY + (aX >> 1)) + 1;
          ax += (-rx * ctx.gR) / mag;
          ay += (-ry * ctx.gR) / mag;
        }
        int32_t idx = row + x;
        if (ax) u[idx] = (int16_t)nsClamp(u[idx] + ((dd * ax * dtQ8 + 65536) >> 17), -NS_VMAX, NS_VMAX);
        if (ay) v[idx] = (int16_t)nsClamp(v[idx] + ((dd * ay * dtQ8 + 65536) >> 17), -NS_VMAX, NS_VMAX);
      }
    }
    base->rhoMean = (int16_t)(rsum / simCells);
  } else {
    base->rhoMean = 0;
  }

  // 1. Optional ambient curl drift
  if (ctx.drift) {
    uint8_t t1 = (uint8_t)((base->frame * 2) & 0xFF);
    uint8_t t2 = (uint8_t)((base->frame * 3) & 0xFF);
    for (int32_t y = 0; y < simH; y++) {
      uint8_t ay = (uint8_t)((y * 256) / simH);
      int32_t row = y * simW;
      for (int32_t x = 0; x < simW; x++) {
        uint8_t ax = (uint8_t)((x * 256) / simW);
        int32_t s1 = nsSinS8(ax + t1), c1s = nsCosS8(ax + t1);
        int32_t s2 = nsSinS8(ay - t1), c2s = nsCosS8(ay - t1);
        int32_t c3s = nsCosS8(ax + ay - t2);
        int32_t dPsiDy = ((-s1 * s2) >> 7) + (c3s >> 1);
        int32_t dPsiDx = (( c1s * c2s) >> 7) + (c3s >> 1);
        int32_t idx = row + x;
        u[idx] = (int16_t)nsClamp(u[idx] + nsDivRound((dPsiDy * dtQ8) >> 8, 24), -NS_VMAX, NS_VMAX);
        v[idx] = (int16_t)nsClamp(v[idx] - nsDivRound((dPsiDx * dtQ8) >> 8, 24), -NS_VMAX, NS_VMAX);
      }
    }
  }

  // 2. Velocity self-advection (fast 1st-order Euler Q8)
  memcpy(u0, u, (size_t)simCells * sizeof(int16_t));
  memcpy(v0, v, (size_t)simCells * sizeof(int16_t));
  int32_t maxCoordX = ((simW - 1) << 8) - 1;
  int32_t maxCoordY = ((simH - 1) << 8) - 1;
  int32_t wrapModX  = simW << 8;
  int32_t wrapModY  = simH << 8;

  for (int32_t y = 0; y < simH; y++) {
    int32_t row = y * simW;
    for (int32_t x = 0; x < simW; x++) {
      int32_t idx = row + x;
      int32_t sxQ8 = (x << 8) - ((u0[idx] * dtQ8) >> 8);
      int32_t syQ8 = (y << 8) - ((v0[idx] * dtQ8) >> 8);
      int32_t x0, y0, x1, y1;
      if (wrap) {
        sxQ8 = nsWrapIdx(sxQ8, wrapModX);
        syQ8 = nsWrapIdx(syQ8, wrapModY);
        x0 = sxQ8 >> 8; y0 = syQ8 >> 8;
        x1 = (x0 + 1 >= simW) ? 0 : (x0 + 1);
        y1 = (y0 + 1 >= simH) ? 0 : (y0 + 1);
      } else {
        sxQ8 = nsClamp(sxQ8, 0, maxCoordX);
        syQ8 = nsClamp(syQ8, 0, maxCoordY);
        x0 = sxQ8 >> 8; y0 = syQ8 >> 8;
        x1 = (x0 + 1 < simW) ? (x0 + 1) : (simW - 1);
        y1 = (y0 + 1 < simH) ? (y0 + 1) : (simH - 1);
      }
      int32_t fx = sxQ8 & 255, fy = syQ8 & 255;
      int32_t ifx = 256 - fx, ify = 256 - fy;
      int32_t r0 = y0 * simW, r1 = y1 * simW;
      u[idx] = (int16_t)(((u0[r0 + x0] * ifx + u0[r0 + x1] * fx) * ify
                        + (u0[r1 + x0] * ifx + u0[r1 + x1] * fx) * fy + 32768) >> 16);
      v[idx] = (int16_t)(((v0[r0 + x0] * ifx + v0[r0 + x1] * fx) * ify
                        + (v0[r1 + x0] * ifx + v0[r1 + x1] * fx) * fy + 32768) >> 16);
    }
  }

  // 3. Viscosity / Vorticity Confinement (c1)
  if (c1 < 64) {
    int32_t vortEps = (((64 - c1) * 104) >> 6) * dtQ8 >> 8;
    for (int32_t y = 0; y < simH; y++) {
      int32_t ym = wrap ? nsWrapStep(y - 1, simH) : ((y > 0) ? y - 1 : 0);
      int32_t yp = wrap ? nsWrapStep(y + 1, simH) : ((y + 1 < simH) ? y + 1 : simH - 1);
      int32_t row = y * simW;
      for (int32_t x = 0; x < simW; x++) {
        int32_t xm = wrap ? nsWrapStep(x - 1, simW) : ((x > 0) ? x - 1 : 0);
        int32_t xp = wrap ? nsWrapStep(x + 1, simW) : ((x + 1 < simW) ? x + 1 : simW - 1);
        int32_t dvdx = v[row + xp] - v[row + xm];
        int32_t dudy = u[yp * simW + x] - u[ym * simW + x];
        curl[row + x] = (int16_t)nsClamp((dvdx - dudy + 1) >> 1, -2048, 2048);
      }
    }
    for (int32_t y = 0; y < simH; y++) {
      if (!wrap && (y == 0 || y == simH - 1)) continue;
      int32_t ym = wrap ? nsWrapStep(y - 1, simH) : (y - 1);
      int32_t yp = wrap ? nsWrapStep(y + 1, simH) : (y + 1);
      int32_t row = y * simW;
      for (int32_t x = 0; x < simW; x++) {
        if (!wrap && (x == 0 || x == simW - 1)) continue;
        int32_t xm = wrap ? nsWrapStep(x - 1, simW) : (x - 1);
        int32_t xp = wrap ? nsWrapStep(x + 1, simW) : (x + 1);
        int32_t idx = row + x;
        int32_t nx = nsAbs(curl[row + xp]) - nsAbs(curl[row + xm]);
        int32_t ny = nsAbs(curl[yp * simW + x]) - nsAbs(curl[ym * simW + x]);
        int32_t ax = nsAbs(nx), ay = nsAbs(ny);
        int32_t mag = ((ax > ay) ? (ax + (ay >> 1)) : (ay + (ax >> 1))) + 8;
        int32_t w = nsClamp(curl[idx], -512, 512);
        u[idx] = (int16_t)nsClamp(u[idx] + nsDivRound( ny * w * vortEps, mag * 64), -NS_VMAX, NS_VMAX);
        v[idx] = (int16_t)nsClamp(v[idx] + nsDivRound(-nx * w * vortEps, mag * 64), -NS_VMAX, NS_VMAX);
      }
    }
  } else if (c1 > 64) {
    int32_t vLevel = c1 - 64;
    int32_t diffC  = (((vLevel * 56) / 191) * dtQ8) >> 8;
    int32_t dragC  = (((vLevel * 38) / 191) * dtQ8) >> 8;
    memcpy(u0, u, (size_t)simCells * sizeof(int16_t));
    memcpy(v0, v, (size_t)simCells * sizeof(int16_t));
    for (int32_t y = 0; y < simH; y++) {
      int32_t ym = wrap ? nsWrapStep(y - 1, simH) : ((y > 0) ? y - 1 : 0);
      int32_t yp = wrap ? nsWrapStep(y + 1, simH) : ((y + 1 < simH) ? y + 1 : simH - 1);
      int32_t row = y * simW;
      for (int32_t x = 0; x < simW; x++) {
        int32_t xm = wrap ? nsWrapStep(x - 1, simW) : ((x > 0) ? x - 1 : 0);
        int32_t xp = wrap ? nsWrapStep(x + 1, simW) : ((x + 1 < simW) ? x + 1 : simW - 1);
        int32_t idx = row + x;
        int32_t lapU = u0[row + xm] + u0[row + xp] + u0[ym * simW + x] + u0[yp * simW + x] - (u0[idx] << 2);
        int32_t lapV = v0[row + xm] + v0[row + xp] + v0[ym * simW + x] + v0[yp * simW + x] - (v0[idx] << 2);
        int32_t nu = u0[idx] + ((lapU * diffC + 128) >> 8);
        int32_t nv = v0[idx] + ((lapV * diffC + 128) >> 8);
        nu -= (nu * dragC) / 512;
        nv -= (nv * dragC) / 512;
        u[idx] = (int16_t)nsClamp(nu, -NS_VMAX, NS_VMAX);
        v[idx] = (int16_t)nsClamp(nv, -NS_VMAX, NS_VMAX);
      }
    }
  }

  if (open) nsColClampEdges(u, v, simW, simH, false);

  // 4. Divergence & NS_ITERS Gauss-Seidel pressure projection
  memset(p, 0, (size_t)simCells * sizeof(int16_t));
  memset(div, 0, (size_t)simCells * sizeof(int16_t));

  for (int32_t y = 0; y < simH; y++) {
    int32_t row = y * simW;
    for (int32_t x = 0; x < simW; x++) {
      int32_t idx = row + x;
      int32_t xm = wrap ? nsWrapStep(x - 1, simW) : (x - 1);
      int32_t xp = wrap ? nsWrapStep(x + 1, simW) : (x + 1);
      int32_t ym = wrap ? nsWrapStep(y - 1, simH) : (y - 1);
      int32_t yp = wrap ? nsWrapStep(y + 1, simH) : (y + 1);
      int32_t uL = (xm < 0)     ? (walls ? -u[idx] : u[idx]) : u[row + xm];
      int32_t uR = (xp >= simW) ? (walls ? -u[idx] : u[idx]) : u[row + xp];
      int32_t vT = (ym < 0)     ? (walls ? -v[idx] : v[idx]) : v[ym * simW + x];
      int32_t vB = (yp >= simH) ? (walls ? -v[idx] : v[idx]) : v[yp * simW + x];
      div[idx] = (int16_t)nsClamp(-(((uR - uL) + (vB - vT) + 1) >> 1), -4096, 4096);
    }
  }

  for (int32_t iter = 0; iter < NS_ITERS; iter++) {
    // Alternate forward/backward sweeps (Symmetric Gauss-Seidel) to eliminate directional pressure bias
    bool rev = (iter & 1) != 0;
    int32_t yStart = rev ? (simH - 2) : 1, yEnd = rev ? 0 : (simH - 1), yStep = rev ? -1 : 1;
    int32_t xStart = rev ? (simW - 2) : 1, xEnd = rev ? 0 : (simW - 1), xStep = rev ? -1 : 1;
    for (int32_t y = yStart; y != yEnd; y += yStep) {
      int32_t row = y * simW;
      for (int32_t x = xStart; x != xEnd; x += xStep) {
        int32_t idx = row + x;
        int32_t pSum = p[idx - 1] + p[idx + 1] + p[idx - simW] + p[idx + simW];
        p[idx] = (int16_t)nsClamp((div[idx] + pSum + 2) >> 2, -8192, 8192);
      }
    }
    int32_t bxStart = rev ? (simW - 1) : 0, bxEnd = rev ? -1 : simW;
    for (int32_t x = bxStart; x != bxEnd; x += xStep) {
      nsColGsBorder(p, div, simW, simH, wrap, walls, x, 0);
      nsColGsBorder(p, div, simW, simH, wrap, walls, x, simH - 1);
    }
    for (int32_t y = yStart; y != yEnd; y += yStep) {
      nsColGsBorder(p, div, simW, simH, wrap, walls, 0, y);
      nsColGsBorder(p, div, simW, simH, wrap, walls, simW - 1, y);
    }
  }

  for (int32_t y = 0; y < simH; y++) {
    int32_t row = y * simW;
    for (int32_t x = 0; x < simW; x++) {
      int32_t idx = row + x;
      int32_t xm = wrap ? nsWrapStep(x - 1, simW) : (x - 1);
      int32_t xp = wrap ? nsWrapStep(x + 1, simW) : (x + 1);
      int32_t ym = wrap ? nsWrapStep(y - 1, simH) : (y - 1);
      int32_t yp = wrap ? nsWrapStep(y + 1, simH) : (y + 1);
      int32_t pSelf = p[idx];
      int32_t pL = (xm < 0)     ? (walls ? pSelf : 0) : p[row + xm];
      int32_t pR = (xp >= simW) ? (walls ? pSelf : 0) : p[row + xp];
      int32_t pT = (ym < 0)     ? (walls ? pSelf : 0) : p[ym * simW + x];
      int32_t pB = (yp >= simH) ? (walls ? pSelf : 0) : p[yp * simW + x];
      u[idx] = (int16_t)nsClamp(u[idx] - ((pR - pL + 1) >> 1), -NS_VMAX, NS_VMAX);
      v[idx] = (int16_t)nsClamp(v[idx] - ((pB - pT + 1) >> 1), -NS_VMAX, NS_VMAX);
    }
  }

  if (walls || open) nsColClampEdges(u, v, simW, simH, walls);

  // 5. Integer Bresenham fade & Fast Single-Pass SWAR RGB Advection (-O2 hot loop)
  uint8_t fadeDec = 0;
  if (c2 > 0) {
    uint32_t rawFade = (((uint32_t)c2 * c2) >> 4) + (uint32_t)c2;
  //  if (c2 > 128) {                                      // extra fade authority in upper half of slider without affecting c2 <= 128
  //    uint32_t hi = (uint32_t)(c2 - 128);
  //    rawFade += hi * hi;
  //  }
    uint16_t fadeStep = (uint16_t)((rawFade * (uint32_t)dtQ8) >> 8);
    if (fadeStep < 1) fadeStep = 1;
    base->fadeAcc += fadeStep;
    if (base->fadeAcc >= 256) {
      fadeDec = (uint8_t)(base->fadeAcc >> 8);
      base->fadeAcc &= 255;
    }
  }

  nsColAdvectDye(ctx, fadeDec);

  // Mirror 1-pixel outer border in walls mode so low-speed edges never starve
  if (walls) {
    for (int32_t y = 1; y < rows - 1; y++) {
      int32_t row = y * cols;
      memcpy(&dyeTmp[row * 3], &dyeTmp[(row + 1) * 3], 3);
      memcpy(&dyeTmp[(row + cols - 1) * 3], &dyeTmp[(row + cols - 2) * 3], 3);
    }
    int32_t botRow = (rows - 1) * cols, prevBotRow = (rows - 2) * cols;
    for (int32_t x = 0; x < cols; x++) {
      memcpy(&dyeTmp[x * 3], &dyeTmp[(cols + x) * 3], 3);
      memcpy(&dyeTmp[(botRow + x) * 3], &dyeTmp[(prevBotRow + x) * 3], 3);
    }
  }

  for (int32_t y = 0; y < rows; y++) {
    int32_t ledRow = y * cols;
    for (int32_t x = 0; x < cols; x++) {
      uint8_t* src = &dyeTmp[(ledRow + x) * 3];
      SEGMENT.setPixelColorXY((int)x, (int)y, RGBW32(src[0], src[1], src[2], 0));
    }
  }
}

// ============================================================================
// SHARED EFFECT FIELD HELPERS
// ============================================================================

struct BiolumState {
  NsBaseState base;
  uint16_t a1, a2, m1, m2;
  uint16_t sx[28], sy[28];
  uint8_t  sp[28];
};

static void nsStepSparks(const NsContext& ctx, BiolumState* st, uint8_t custom3, int32_t dtQ8) {
  int32_t numSparks = nsClamp(1 + (((int32_t)custom3 * 27 + 15) / 31), 1, 28);
  int32_t rad8 = nsClamp((640 * ctx.radScaleQ8) >> 8, 256, 1600);
  int32_t sparkRad8 = nsClamp((rad8 * 8) >> 4, 210, 760);
  int32_t maxX8 = (ctx.cols - 1) << 8, maxY8 = (ctx.rows - 1) << 8;
  int32_t modX = ctx.cols << 8, modY = ctx.rows << 8;
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t i = 0; i < numSparks; i++) {
    int32_t sx = nsClamp(((int32_t)st->sx[i] * ctx.stepX_Q16) >> 24, 0, ctx.simW - 1);
    int32_t sy = nsClamp(((int32_t)st->sy[i] * ctx.stepY_Q16) >> 24, 0, ctx.simH - 1);
    int32_t idx = sy * ctx.simW + sx;
    int32_t vx8 = (((ctx.u[idx] * ctx.velScaleX_Q8) >> 8) * 320) >> 8;
    int32_t vy8 = (((ctx.v[idx] * ctx.velScaleY_Q8) >> 8) * 320) >> 8;
    int32_t nx = (int32_t)st->sx[i] + ((vx8 * dtQ8) >> 8);
    int32_t ny = (int32_t)st->sy[i] + ((vy8 * dtQ8) >> 8);
    bool stalled = (nsAbs(vx8) + nsAbs(vy8) < 12) && (hw_random8() < 10);

    if (ctx.wrap && !stalled) {
      nx = nsWrapIdx(nx, modX);
      ny = nsWrapIdx(ny, modY);
    } else if (stalled || nx < 256 || nx >= maxX8 || ny < 256 || ny >= maxY8) {
      nx = ctx.marginQ8 + ((hw_random8() * ctx.spanX) >> 8);
      ny = ctx.marginQ8 + ((hw_random8() * ctx.spanY) >> 8);
      st->sp[i] = (uint8_t)(basePal + hw_random8(180));
    }
    st->sx[i] = (uint16_t)nx;
    st->sy[i] = (uint16_t)ny;
    uint32_t col = nsPal((uint8_t)(st->sp[i] + basePal));
    nsInjectQ8(ctx, nx, ny, 0, 0, col, sparkRad8, 220);
  }
}

static void nsApplyCurlGlow(const NsContext& ctx, uint8_t basePal, uint8_t intensity, int32_t dtQ8) {
  int32_t sens = 6 + ((intensity * 36) >> 8);
  constexpr int32_t curlThresh = 64;
  for (int32_t sy = 1; sy < ctx.simH - 1; sy++) {
    int32_t sRow = sy * ctx.simW;
    int32_t y0 = (sy * ctx.rows) / ctx.simH;
    int32_t y1 = nsMax(y0 + 1, ((sy + 1) * ctx.rows) / ctx.simH);
    for (int32_t sx = 1; sx < ctx.simW - 1; sx++) {
      int32_t idx = sRow + sx;
      int32_t dvdx = ctx.v[idx + 1] - ctx.v[idx - 1];
      int32_t dudy = ctx.u[idx + ctx.simW] - ctx.u[idx - ctx.simW];
      int32_t mag = nsAbs(dvdx - dudy) >> 1;
      if (mag <= curlThresh) continue;
      int32_t glow = nsClamp(((((mag - curlThresh) * sens) >> 8) * dtQ8) >> 8, 0, 165);
      if (!glow) continue;
      uint32_t col = nsPal((uint8_t)(basePal + (mag >> 2)));
      int32_t x0 = (sx * ctx.cols) / ctx.simW;
      int32_t x1 = nsMax(x0 + 1, ((sx + 1) * ctx.cols) / ctx.simW);
      for (int32_t y = y0; y < y1 && y < ctx.rows; y++) {
        for (int32_t x = x0; x < x1 && x < ctx.cols; x++) {
          SEGMENT.setPixelColorXY((int)x, (int)y, color_blend(SEGMENT.getPixelColorXY(x, y), col, (uint8_t)glow));
        }
      }
    }
  }
}

static void nsApplyLorentzSwirl(const NsContext& ctx, bool binary, uint8_t orbitA,
                                int32_t r0, int32_t r02, int32_t V, int32_t dtQ8) {
  int32_t scx8 = (ctx.simW - 1) << 7;
  int32_t scy8 = (ctx.simH - 1) << 7;
  int32_t sepSim8 = binary ? nsMin(ctx.simW, ctx.simH) * 56 : 0;
  int32_t oxSim = (nsCosS8(orbitA) * sepSim8) >> 7;
  int32_t oySim = (nsSinS8(orbitA) * sepSim8) >> 7;
  int32_t cores = binary ? 2 : 1;
  int32_t coreSX0 = binary ? scx8 + oxSim : scx8;
  int32_t coreSY0 = binary ? scy8 + oySim : scy8;
  int32_t coreSX1 = scx8 - oxSim;
  int32_t coreSY1 = scy8 - oySim;
  int32_t lam = nsMax(1, (14 * dtQ8 + 128) >> 8);

  for (int32_t j = 0; j < ctx.simH; j++) {
    int32_t y8 = j << 8;
    for (int32_t i = 0; i < ctx.simW; i++) {
      int32_t x8 = i << 8;
      int32_t tu = 0, tv = 0;
      for (int32_t g = 0; g < cores; g++) {
        int32_t dx = (x8 - (g == 0 ? coreSX0 : coreSX1)) >> 8;
        int32_t dy = (y8 - (g == 0 ? coreSY0 : coreSY1)) >> 8;
        int32_t den = r02 + dx * dx + dy * dy;
        int32_t gain = (V * r0) / den;
        tu += -dy * gain;
        tv +=  dx * gain;
      }
      int32_t idx = j * ctx.simW + i;
      if (!(ctx.walls && i == 0))
        ctx.u[idx] = (int16_t)nsClamp(ctx.u[idx] + (((tu - ctx.u[idx]) * lam) >> 8), -NS_VMAX, NS_VMAX);
      if (!(ctx.walls && j == 0))
        ctx.v[idx] = (int16_t)nsClamp(ctx.v[idx] + (((tv - ctx.v[idx]) * lam) >> 8), -NS_VMAX, NS_VMAX);
    }
  }
}

static void nsApplyCrosswind(const NsContext& ctx, bool up, uint8_t t1, uint8_t t2, int32_t dtQ8) {
  constexpr int32_t windAmp = 105;
  int32_t windLam = nsMax(1, (10 * dtQ8 + 128) >> 8);
  int32_t iStart = ctx.walls ? 1 : 0;
  for (int32_t j = 0; j < ctx.simH; j++) {
    int32_t hgt = up ? (((ctx.simH - j) << 8) / ctx.simH) : (((j + 1) << 8) / ctx.simH);
    int32_t targetU = (windAmp * (((nsSinS8(t1 >> 1) * (80 + hgt)) >> 8)
                    + ((nsSinS8((uint8_t)(t2 + j * 18)) * 90) >> 8))) >> 7;
    int32_t row = j * ctx.simW;
    for (int32_t i = iStart; i < ctx.simW; i++) {
      ctx.u[row + i] = (int16_t)nsClamp(ctx.u[row + i] + (((targetU - ctx.u[row + i]) * windLam) >> 8), -NS_VMAX, NS_VMAX);
    }
  }
}

static void nsApplyConvectionRolls(const NsContext& ctx, int32_t cellV, int32_t dtQ8) {
  int32_t lam = nsMax(1, (10 * dtQ8 + 128) >> 8);
  for (int32_t j = 0; j < ctx.simH; j++) {
    uint8_t ay = (uint8_t)((j << 7) / ctx.simH);
    int32_t sY = nsSinS8(ay), cY = nsCosS8(ay);
    int32_t row = j * ctx.simW;
    for (int32_t i = 0; i < ctx.simW; i++) {
      uint8_t ax = (uint8_t)((i << 8) / ctx.simW);
      int32_t tu =  (nsSinS8(ax) * cY * cellV) >> 14;
      int32_t tv = -(nsCosS8(ax) * sY * cellV) >> 14;
      if (!(ctx.walls && i == 0))
        ctx.u[row + i] = (int16_t)nsClamp(ctx.u[row + i] + (((tu - ctx.u[row + i]) * lam) >> 8), -NS_VMAX, NS_VMAX);
      if (!(ctx.walls && j == 0))
        ctx.v[row + i] = (int16_t)nsClamp(ctx.v[row + i] + (((tv - ctx.v[row + i]) * lam) >> 8), -NS_VMAX, NS_VMAX);
    }
  }
}

// ============================================================================
// 12 NAVIER-STOKES WLED 2D EFFECTS
// ============================================================================

// 1. NS Navier Ink
struct NavierInkState {
  NsBaseState base;
  uint16_t phaseQ8[32];                                  // per-flame pulse phase (Q8, high byte = 0..255 angle)
  uint16_t freq[32];                                     // per-flame flicker speed (wanders randomly)
};

static void mode_2D_navier_ink(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(NavierInkState), SEGMENT.check2, SEGMENT.check3)) FX_FALLBACK_STATIC; // check2=Drift, check3=Wrap
  NavierInkState* st = reinterpret_cast<NavierInkState*>(SEGENV.data);
  if (ctx.justReset) {
    for (int32_t i = 0; i < 32; i++) {
      st->phaseQ8[i] = (uint16_t)hw_random8() << 8;      // randomize starting phase per nozzle
      st->freq[i]    = (uint16_t)(340 + hw_random8(200) * 2); // initial flicker rate
    }
  }
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  int32_t maxF = nsClamp(ctx.cols >> 2, 1, 32);          // at most 1 flame per 4 columns, capped at 32
  int32_t numF = 1 + (((int32_t)SEGMENT.custom3 * (maxF - 1) + 15) / 31); // map 5-bit Flames slider (0..31) to 1..maxF
  int32_t yInk = (ctx.rows - 1) << 8;                    // bottom-row dye nozzle Y in Q8 pixels
  int32_t yVel = yInk - ((ctx.rows << 8) / ctx.simH);    // velocity nozzle Y, 1 sim-cell above the bottom row
  int32_t rad8 = nsClamp((460 * ctx.radScaleQ8) >> 8, 224, 1400); // nozzle radius in Q8 pixels
  int32_t maxX = (ctx.cols - 1) << 8;
  int32_t jAmp = (ctx.cols << 8) / (numF << 1);          // Perlin X-jitter range (~half nozzle spacing, Q8)
  int32_t gxPos[32];                                     // reuse jittered nozzle X between velocity & dye passes
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t i = 0; i < numF; i++) {
    if (hw_random8() < 10) st->freq[i] = (uint16_t)nsClamp((int32_t)st->freq[i] + (int32_t)hw_random8(33) - 16, 300, 840); // occasional random-walk frequency drift
    st->phaseQ8[i] = (uint16_t)(st->phaseQ8[i] + ((st->freq[i] * dtQ8) >> 8));
    uint8_t ph = (uint8_t)(st->phaseQ8[i] >> 8);         // 0..255 cycle angle
    uint8_t w  = sin8_t(ph);                             // 0..255 pulse wave
    int32_t jitter = (((int32_t)perlin8((uint16_t)(i * 5731), (uint16_t)(st->phaseQ8[i] >> 2)) - 128) * jAmp) >> 7;
    int32_t gx = (((2 * i + 1) * (ctx.cols << 8)) / (2 * numF)) - 128 + jitter; // evenly spaced nozzle X + Perlin jitter (Q8)
    if (!ctx.wrap) gx = nsClamp(gx, 0, maxX);
    gxPos[i] = gx;
    int32_t vy = ((100 + ((w * 340) >> 8)) * ctx.velMagQ8) >> 8;       // pulsing upward jet speed
    int32_t vx = (((int32_t)perlin8((uint16_t)(i * 731), (uint16_t)(st->phaseQ8[i] >> 1)) - 128) * vy) >> 8; // random smooth angular sway per flame
    nsInjectQ8(ctx, gx, yVel, vx, -vy, 0, rad8, 180);                  // inject upward velocity only (col=0)
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
  // Inject flame base dye after advection so fast upward jets never tear black gaps into the nozzle rows
  for (int32_t i = 0; i < numF; i++) {
    uint8_t w  = sin8_t((uint8_t)(st->phaseQ8[i] >> 8));
    //int32_t mix = nsClamp(36 + ((SEGMENT.intensity * 115) >> 8) + ((w * (45 + ((SEGMENT.intensity * 80) >> 8))) >> 8), 28, 240); // dye opacity driven by Activity + pulse
    int32_t mix = nsClamp(16 + (SEGMENT.intensity >> 2) + ((w * (32 + ((SEGMENT.intensity * 80) >> 8))) >> 8), 5, 200); // dye opacity driven by Activity + pulse
    uint32_t col = nsPal((uint8_t)(basePal + i * 36));
    nsInjectQ8(ctx, gxPos[i], yInk, 0, 0, col, rad8, mix); // inject color only at same jittered X (vx=vy=0)
  }
}
static const char _data_FX_MODE_NS_NAVIER_INK[] PROGMEM =
  "NS Navier Ink@Speed,Activity,Visc,Fade,Flames,Walls,Drift,Wrap;!,!;!;2;sx=160,ix=155,c1=28,c2=95,c3=15,o1=1,o2=0,o3=0,pal=69";

// 2. NS Biolum Wake
static void mode_2D_biolum_wake(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(BiolumState), false, SEGMENT.check3)) FX_FALLBACK_STATIC; // check3=Wrap
  BiolumState* st = reinterpret_cast<BiolumState*>(SEGENV.data);
  if (ctx.justReset) {
    st->a1 = 0; st->a2 = 73u << 8; st->m1 = 0; st->m2 = 0; // start two swimmers out of phase (a=orbit, m=modulation)
    for (int32_t i = 0; i < 28; i++) {
      st->sx[i] = (uint16_t)(ctx.marginQ8 + ((hw_random8() * ctx.spanX) >> 8)); // random spark X in Q8 pixels
      st->sy[i] = (uint16_t)(ctx.marginQ8 + ((hw_random8() * ctx.spanY) >> 8)); // random spark Y in Q8 pixels
      st->sp[i] = (uint8_t)(i * 9);                      // staggered spark palette offset
    }
  }
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->a1 = (uint16_t)(st->a1 + ((1250 * dtQ8) >> 8));    // swimmer 1 orbit phase (CW)
  st->a2 = (uint16_t)(st->a2 - ((964  * dtQ8) >> 8));    // swimmer 2 orbit phase (CCW)
  st->m1 = (uint16_t)(st->m1 + ((412  * dtQ8) >> 8));    // swimmer 1 Lissajous X-amplitude modulation
  st->m2 = (uint16_t)(st->m2 - ((395  * dtQ8) >> 8));    // swimmer 2 Lissajous Y-amplitude modulation

  uint8_t a1 = (uint8_t)(st->a1 >> 8), a2 = (uint8_t)(st->a2 >> 8);
  int32_t cx = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7; // panel center in Q8 pixels ((cols-1)/2 * 256)
  int32_t r1x = (ctx.cols * 77) >> 8, r1y = (ctx.rows * 77) >> 8; // swimmer 1 orbit radii (~30% of panel)
  int32_t r2x = (ctx.cols * 72) >> 8, r2y = (ctx.rows * 72) >> 8; // swimmer 2 orbit radii (~28% of panel)
  int32_t vM  = (ctx.velMagQ8 * 440) >> 8;               // swimmer thrust magnitude
  int32_t r8  = nsClamp((640 * ctx.radScaleQ8) >> 8, 256, 1600); // base wake brush radius in Q8 pixels

  // Lissajous swimmer positions in Q8 pixels (r*2 * sinS8(-128..127) = Q8 offset)
  int32_t x1 = cx + (((nsCosS8(a1) * nsCosS8((uint8_t)(st->m1 >> 8))) >> 7) * (r1x << 1));
  int32_t y1 = cy + nsSinS8(a1) * (r1y << 1);
  int32_t x2 = cx + nsCosS8(a2) * (r2x << 1);
  int32_t y2 = cy + (((nsSinS8(a2) * nsSinS8((uint8_t)(st->m2 >> 8))) >> 7) * (r2y << 1));

  // Push fluid tangentially along each swimmer's path without injecting dye (col=0); curl glow lights the wake
  nsInjectQ8(ctx, x1, y1, (-nsSinS8(a1) * vM) >> 7, ( nsCosS8(a1) * vM) >> 7, 0, (r8 * 18) >> 4, 180);
  nsInjectQ8(ctx, x2, y2, ( nsSinS8(a2) * vM) >> 7, (-nsCosS8(a2) * vM) >> 7, 0, (r8 * 18) >> 4, 180);

  if (SEGMENT.check2) nsStepSparks(ctx, st, SEGMENT.custom3, dtQ8); // check2=Sparks, custom3=spark count
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
  if (SEGMENT.intensity) nsApplyCurlGlow(ctx, (uint8_t)(st->base.colorPhaseQ8 >> 8), SEGMENT.intensity, dtQ8); // intensity=Wake Glow
}
static const char _data_FX_MODE_NS_BIOLUM_WAKE[] PROGMEM =
  "NS Biolum Wake@Speed,Wake Glow,Visc,Fade,Sparks,Walls,Sparks,Wrap;!,!;!;2;sx=165,ix=155,c1=24,c2=58,c3=14,o1=1,o2=1,o3=0";

// 3. NS Spiral Galaxy
struct SpiralGalaxyState {
  NsBaseState base;
  uint16_t armQ8, cycQ8, dxQ8, dyQ8;                     // arm rotation, supernova cycle, and center-wander X/Y phases
};

static void mode_2D_spiral_galaxy(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(SpiralGalaxyState), SEGMENT.check2, SEGMENT.check3)) FX_FALLBACK_STATIC; // check2=Drift, check3=Wrap
  SpiralGalaxyState* st = reinterpret_cast<SpiralGalaxyState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->armQ8 = (uint16_t)(st->armQ8 + ((1430 * dtQ8) >> 8)); // spin the 4 galaxy arms
  st->cycQ8 = (uint16_t)(st->cycQ8 + ((468  * dtQ8) >> 8)); // inward-pull vs outward-supernova cycle
  st->dxQ8  = (uint16_t)(st->dxQ8  + ((136  * dtQ8) >> 8)); // slow core X wander
  st->dyQ8  = (uint16_t)(st->dyQ8  + ((178  * dtQ8) >> 8)); // slow core Y wander (incommensurate rate)

  uint8_t c3_8 = nsC3ToU8(SEGMENT.custom3);              // expand 5-bit Wander slider to 0..255
  int32_t rSign = (nsSinS8((uint8_t)(st->cycQ8 >> 8)) > (-128 + ((SEGMENT.intensity * 200) >> 8))) ? -115 : 320; // radial push: -115=inward spiral, +320=supernova burst
  int32_t wQ8   = 64 + (((int32_t)c3_8 * 345) >> 8);     // wander amplitude scale (Q8)
  int32_t driftX = (((ctx.cols * 36) >> 8) * wQ8) >> 8;  // core X roam radius in pixels
  int32_t driftY = (((ctx.rows * 36) >> 8) * wQ8) >> 8;  // core Y roam radius in pixels
  int32_t gx = ((ctx.cols - 1) << 7) + nsCosS8((uint8_t)(st->dxQ8 >> 8)) * (driftX << 1); // core X in Q8 pixels
  int32_t gy = ((ctx.rows - 1) << 7) + nsSinS8((uint8_t)(st->dyQ8 >> 8)) * (driftY << 1); // core Y in Q8 pixels
  int32_t armR = ctx.minDim * 61;                        // arm nozzle radius (~24% of minDim in Q8)
  int32_t rad8 = nsClamp(((368 + (((int32_t)c3_8 * 320) >> 8)) * ctx.radScaleQ8) >> 8, 224, 1450);
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);
  uint8_t baseArm = (uint8_t)(st->armQ8 >> 8);

  for (int32_t a = 0; a < 4; a++) {
    uint8_t ang = (uint8_t)(baseArm + a * 64);           // 4 arms spaced 90 deg apart (64/256)
    int32_t cA = nsCosS8(ang), sA = nsSinS8(ang);
    // Combine radial component (rSign) with tangential swirl (345)
    int32_t vx = ((((cA * rSign) - (sA * 345)) >> 8) * ctx.velMagQ8) >> 7;
    int32_t vy = ((((sA * rSign) + (cA * 345)) >> 8) * ctx.velMagQ8) >> 7;
    uint32_t col = nsPal((uint8_t)(basePal + a * 64));
    nsInjectQ8(ctx, gx + ((cA * armR) >> 7), gy + ((sA * armR) >> 7), vx, vy, col, rad8, 185);
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_SPIRAL_GALAXY[] PROGMEM =
  "NS Spiral Galaxy@Speed,Supernova,Visc,Fade,Wander,Walls,Drift,Wrap;!,!;!;2;sx=160,ix=120,c1=24,c2=46,c3=12,o1=1,o2=0,o3=0";

// 4. NS Magnetic Dipoles
struct DipolesState {
  NsBaseState base;
  uint16_t dipQ8, spinQ8;                                // dipole orbit phase & nozzle spin phase (Q8)
};

static void mode_2D_magnetic_dipoles(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(DipolesState), SEGMENT.check2, SEGMENT.check3)) FX_FALLBACK_STATIC; // check2=Drift, check3=Wrap
  DipolesState* st = reinterpret_cast<DipolesState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->dipQ8  = (uint16_t)(st->dipQ8  + ((650 * dtQ8) >> 8)); // rotate the pair of poles around panel center
  st->spinQ8 = (uint16_t)(st->spinQ8 + ((834 * dtQ8) >> 8)); // spin the 4 nozzles around each pole

  uint8_t c3_8 = nsC3ToU8(SEGMENT.custom3);              // expand 5-bit Nozzle slider to 0..255
  uint8_t dipA = (uint8_t)(st->dipQ8 >> 8);
  int32_t sep  = 26 + ((SEGMENT.intensity * 66) >> 8);   // pole separation fraction (10%..36% of panel)
  int32_t ox   = nsCosS8(dipA) * ((ctx.cols * sep) >> 7); // pole X offset from center in Q8 pixels
  int32_t oy   = nsSinS8(dipA) * ((ctx.rows * sep) >> 7); // pole Y offset from center in Q8 pixels
  int32_t cx   = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7; // panel center in Q8 pixels
  int32_t off  = ctx.minDim * 20;                        // nozzle ring radius around each pole (Q8)
  int32_t vM   = (ctx.velMagQ8 * 355) >> 8;              // tangential jet speed
  int32_t rad8 = nsClamp(((320 + (((int32_t)c3_8 * 320) >> 8)) * ctx.radScaleQ8) >> 8, 224, 1450);
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);
  uint32_t col1 = nsPal(basePal);                        // north-pole color
  uint32_t col2 = nsPal((uint8_t)(basePal + 128));       // south-pole complementary color

  for (int32_t k = 0; k < 4; k++) {
    uint8_t a = (uint8_t)((st->spinQ8 >> 8) + k * 64);   // 4 nozzles at 90 deg intervals
    int32_t dx = (nsCosS8(a) * off) >> 7, dy = (nsSinS8(a) * off) >> 7;
    int32_t vx = (-nsSinS8(a) * vM) >> 7, vy = (nsCosS8(a) * vM) >> 7; // tangential vortex velocity
    nsInjectQ8(ctx, cx + ox + dx, cy + oy + dy,  vx,  vy, col1, rad8, 165); // CW pole
    nsInjectQ8(ctx, cx - ox + dx, cy - oy + dy, -vx, -vy, col2, rad8, 165); // counter-rotating CCW pole
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_DIPOLES[] PROGMEM =
  "NS Magnetic Dipoles@Speed,Separation,Visc,Fade,Nozzle,Walls,Drift,Wrap;!,!;!;2;sx=160,ix=145,c1=24,c3=13,o1=1,o2=0,o3=0";

// 5. NS Thermal Rift
struct ThermalRiftState {
  NsBaseState base;
  uint16_t t1Q8, t2Q8;                                   // slow sway phase & faster pulse/palette phase (Q8)
};

static void mode_2D_thermal_rift(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(ThermalRiftState), false, false)) FX_FALLBACK_STATIC;
  ThermalRiftState* st = reinterpret_cast<ThermalRiftState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->t1Q8 = (uint16_t)(st->t1Q8 + ((560 * dtQ8) >> 8));
  st->t2Q8 = (uint16_t)(st->t2Q8 + ((920 * dtQ8) >> 8));
  uint8_t t1 = (uint8_t)(st->t1Q8 >> 8), t2 = (uint8_t)(st->t2Q8 >> 8);

  ctx.dmode = 2; // Blue sinks, Red rises
  int32_t gAmp = 45 + ((SEGMENT.intensity * 130) >> 8);  // buoyancy strength from Thermal slider
  ctx.gy = SEGMENT.check3 ? -gAmp : gAmp;                // check3=Flip G inverts buoyancy direction

  int32_t pairs = 1 + (SEGMENT.custom3 >> 3); // 1..4 pairs across 0..31
  int32_t rad8  = nsClamp(((480 - pairs * 32) * ctx.radScaleQ8) >> 8, 224, 1500);
  int32_t vM    = (ctx.velMagQ8 * (170 + ((SEGMENT.intensity * 145) >> 8))) >> 8;
  int32_t maxX  = ((ctx.cols - 1) << 8) - ctx.marginQ8;  // rightmost safe nozzle X in Q8 pixels
  int32_t maxY  = ((ctx.rows - 1) << 8) - ctx.marginQ8;  // bottommost safe nozzle Y in Q8 pixels
  uint8_t hotI  = (uint8_t)(198 + ((nsSinS8(t2) * 44) >> 7)); // warm end of palette
  uint8_t coldI = (uint8_t)(54  + ((nsSinS8((uint8_t)(t2 + 64)) * 44) >> 7)); // cool end of palette

  if (SEGMENT.check2) {                                  // check2=Crossfire: angled corner jets
    for (int32_t p = 0; p < pairs; p++) {
      bool right = (p & 1) != 0;                         // alternate left/right sides
      int32_t spread = (p >> 1) * (ctx.cols * 42);       // offset extra pairs inward from corners
      int32_t sp = (vM * (210 + ((sin8_t((uint8_t)(t2 + p * 73)) * 140) >> 8))) >> 8; // pulsing jet speed
      uint8_t aH = (uint8_t)((right ? 160 : 224) + ((nsSinS8((uint8_t)(t1 + p * 57)) * 20) >> 7)); // upward-inward aim angle (hot)
      uint8_t aC = (uint8_t)((right ?  96 :  32) + ((nsSinS8((uint8_t)(t1 + 91 + p * 61)) * 20) >> 7)); // downward-inward aim angle (cold)
      int32_t x  = right ? (maxX - spread) : (ctx.marginQ8 + spread);
      uint32_t cH = nsPal((uint8_t)(hotI  + p * 14));
      uint32_t cC = nsPal((uint8_t)(coldI + p * 14));
      nsInjectQ8(ctx, x, maxY,         (nsCosS8(aH) * sp) >> 7, (nsSinS8(aH) * sp) >> 7, cH, rad8, 220); // hot jet from bottom
      nsInjectQ8(ctx, x, ctx.marginQ8, (nsCosS8(aC) * sp) >> 7, (nsSinS8(aC) * sp) >> 7, cC, rad8, 220); // cold jet from top
    }
  } else {                                               // default: vertical opposing plumes that sway horizontally
    for (int32_t p = 0; p < pairs; p++) {
      int32_t bx = (((2 * p + 1) * (ctx.cols << 8)) / (2 * pairs)) - 128; // base X for pair p in Q8 pixels
      int32_t swayH = (nsSinS8((uint8_t)(t1 + p * 79)) * (ctx.cols * 38)) >> 7;
      int32_t swayC = (nsSinS8((uint8_t)(((t1 * 3) >> 1) + 90 + p * 67)) * (ctx.cols * 42)) >> 7;
      int32_t sp = (vM * (180 + ((sin8_t((uint8_t)(t2 + p * 95)) * 120) >> 8))) >> 8;
      int32_t vxH = (nsSinS8((uint8_t)(t2 + p * 41)) * sp) >> 9; // slight lateral shear
      int32_t vxC = (nsSinS8((uint8_t)(t2 + 128 + p * 53)) * sp) >> 9;
      uint32_t cH = nsPal((uint8_t)(hotI  + p * 12));
      uint32_t cC = nsPal((uint8_t)(coldI + p * 12));
      nsInjectQ8(ctx, nsClamp(bx + swayH, ctx.marginQ8, maxX), maxY,         vxH, -sp, cH, rad8, 175); // hot rising from bottom
      nsInjectQ8(ctx, nsClamp(bx + swayC, ctx.marginQ8, maxX), ctx.marginQ8, vxC,  sp, cC, rad8, 175); // cold sinking from top
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_THERMAL_RIFT[] PROGMEM =
  "NS Thermal Rift@Speed,Thermal,Visc,Fade,Jet Pairs,Walls,Crossfire,Flip G;!,!;!;2;sx=155,ix=175,c1=28,c3=12,o1=1,o2=0,o3=0";

// 6. NS Jet Collider
struct JetColliderState {
  NsBaseState base;
  uint16_t rotQ8, pulQ8;                                 // nozzle rotation phase & firing-pulse phase (Q8)
};

static void mode_2D_jet_collider(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(JetColliderState), false, false)) FX_FALLBACK_STATIC;
  JetColliderState* st = reinterpret_cast<JetColliderState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->rotQ8 = (uint16_t)(st->rotQ8 + ((520  * dtQ8) >> 8));
  st->pulQ8 = (uint16_t)(st->pulQ8 + ((1240 * dtQ8) >> 8));

  int32_t jets = nsClamp(2 + (((int32_t)SEGMENT.custom3 * 4 + 15) / 31), 2, 6); // map 5-bit Jets slider to 2..6
  int32_t cx = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7; // panel center in Q8 pixels
  int32_t rx = cx - ctx.marginQ8, ry = cy - ctx.marginQ8, hubR = ctx.minDim * 22; // rim radii & pinwheel hub radius
  int32_t rad8   = nsClamp(((500 - jets * 36) * ctx.radScaleQ8) >> 8, 224, 1500);
  int32_t thresh = 190 - ((SEGMENT.intensity * 185) >> 8); // pulse gate threshold (higher Pulse Duty = lower thresh)
  uint8_t rot = (uint8_t)(st->rotQ8 >> 8), pul = (uint8_t)(st->pulQ8 >> 8);
  uint8_t aimOff = SEGMENT.check3 ? 28 : 0;              // check3=Swirl Aim tilts jets ~40 deg off-center
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t k = 0; k < jets; k++) {
    uint8_t w = sin8_t((uint8_t)(pul + k * 43));         // staggered pulse wave per jet
    if (w < thresh) continue;                            // jet is off during low part of duty cycle
    int32_t env = 120 + (((w - thresh) * 165) / nsMax(1, 255 - thresh)); // smooth burst envelope (120..285)
    int32_t sp  = (((ctx.velMagQ8 * 420) >> 8) * env) >> 8;
    uint8_t a   = (uint8_t)(((k * 256) / jets) + (SEGMENT.check2 ? rot : ((nsSinS8((uint8_t)(rot + k * 41)) * 18) >> 7))); // nozzle azimuth
    uint32_t col = nsPal((uint8_t)(basePal + ((k * 256) / jets)));

    if (SEGMENT.check2) {                                // check2=Pinwheel: fire outward from spinning central hub
      uint8_t fA = (uint8_t)(a + aimOff);
      nsInjectQ8(ctx, cx + ((nsCosS8(a) * hubR) >> 7), cy + ((nsSinS8(a) * hubR) >> 7),
                 (nsCosS8(fA) * sp) >> 5, (nsSinS8(fA) * sp) >> 5, col, rad8, 230);
    } else {                                             // default: fire inward from rim toward center (+128 = 180 deg)
      uint8_t fA = (uint8_t)(a + 128 + aimOff + ((nsSinS8((uint8_t)((rot << 1) + k * 67)) * 12) >> 7));
      nsInjectQ8(ctx, cx + ((nsCosS8(a) * rx) >> 7), cy + ((nsSinS8(a) * ry) >> 7),
                 (nsCosS8(fA) * sp) >> 7, (nsSinS8(fA) * sp) >> 7, col, rad8, 240);
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_JET_COLLIDER[] PROGMEM =
  "NS Jet Collider@Speed,Pulse Duty,Visc,Fade,Jets,Walls,Pinwheel,Swirl Aim;!,!;!;2;sx=155,ix=165,c1=36,c3=8,o1=1,o2=0,o3=0";

// 7. NS Kaleido Ink
struct KaleidoState {
  NsBaseState base;
  uint16_t a1Q8, a2Q8, a3Q8;                             // Lissajous X, Y, and breathing-envelope phases (Q8)
};

static void mode_2D_kaleido_ink(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(KaleidoState), false, SEGMENT.check3)) FX_FALLBACK_STATIC; // check3=Wrap
  KaleidoState* st = reinterpret_cast<KaleidoState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->a1Q8 = (uint16_t)(st->a1Q8 + ((580 * dtQ8) >> 8));
  st->a2Q8 = (uint16_t)(st->a2Q8 + ((915 * dtQ8) >> 8));
  st->a3Q8 = (uint16_t)(st->a3Q8 + ((175 * dtQ8) >> 8));

  int32_t folds = nsClamp(2 + (((int32_t)SEGMENT.custom3 * 6 + 15) / 31), 2, 8); // map 5-bit Symmetry slider to 2..8
  uint8_t a1 = (uint8_t)(st->a1Q8 >> 8), a2 = (uint8_t)(st->a2Q8 >> 8), a3 = (uint8_t)(st->a3Q8 >> 8);
  int32_t cx = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7, R = ctx.minDim * 102; // center & max roam radius (~40% of minDim in Q8)
  // Base brush offset (bx, by) on a breathing Lissajous curve
  int32_t bx = (nsSinS8(a1) * ((R * (145 + ((sin8_t(a3) * 110) >> 8))) >> 8)) >> 7;
  int32_t by = (nsSinS8(a2) * ((R * (145 + ((sin8_t((uint8_t)(a3 + 64)) * 110) >> 8))) >> 8)) >> 7;
  int32_t th = (ctx.velMagQ8 * (18 + ((SEGMENT.intensity * 240) >> 8))) >> 8; // jet thrust from Jet Melt slider
  int32_t dvx = (nsCosS8(a1) * th) >> 7, dvy = (nsCosS8(a2) * th) >> 7;      // tangent velocity of the Lissajous curve
  int32_t rad8 = nsClamp(((240 + ((SEGMENT.intensity * 140) >> 8)) * ctx.radScaleQ8) >> 8, 170, 960);
  int32_t mirrors = SEGMENT.check2 ? 2 : 1;              // check2=Mirror adds a Y-reflected copy per fold
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t k = 0; k < folds; k++) {
    uint8_t ang = (uint8_t)((k * 256) / folds);          // fold rotation angle
    int32_t ca = nsCosS8(ang), sa = nsSinS8(ang);
    for (int32_t m = 0; m < mirrors; m++) {
      int32_t py = m ? -by : by;                         // mirror Y position when m==1
      int32_t vy = m ? -dvy : dvy;                       // mirror Y velocity when m==1
      uint32_t col = nsPal((uint8_t)(basePal + ang + m * 96 + (a1 >> 1)));
      // Rotate (bx, py) and (dvx, vy) by fold angle ang
      nsInjectQ8(ctx, cx + ((bx * ca - py * sa) >> 7), cy + ((bx * sa + py * ca) >> 7),
                 (dvx * ca - vy * sa) >> 7, (dvx * sa + vy * ca) >> 7, col, rad8, 240);
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_KALEIDO_INK[] PROGMEM =
  "NS Kaleido Ink@Speed,Jet Melt,Visc,Fade,Symmetry,Walls,Mirror,Wrap;!,!;!;2;sx=145,ix=95,c1=110,c3=16,o1=1,o2=1,o3=0";

// 8. NS Vortex Reactor
struct VortexReactorState {
  NsBaseState base;
  uint16_t orbQ8, armQ8;                                 // binary-core orbit phase & emitter-arm spin phase (Q8)
};

static void mode_2D_vortex_reactor(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(VortexReactorState), false, false)) FX_FALLBACK_STATIC;
  VortexReactorState* st = reinterpret_cast<VortexReactorState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->orbQ8 = (uint16_t)(st->orbQ8 + ((540  * dtQ8) >> 8));
  st->armQ8 = (uint16_t)(st->armQ8 + ((1080 * dtQ8) >> 8));

  bool binary = SEGMENT.check2, outward = SEGMENT.check3; // check2=Binary twin cores, check3=Outward repulsion
  uint8_t orbitA = (uint8_t)(st->orbQ8 >> 8), armA = (uint8_t)(st->armQ8 >> 8);
  ctx.dmode = 1;                                         // brightness-weighted radial force
  int32_t gAmp = 70 + ((SEGMENT.intensity * 170) >> 8);  // radial pull/push strength from Vortex slider
  ctx.gR = outward ? -gAmp : (gAmp >> 1);                // negative pushes outward, positive pulls inward

  int32_t r0 = nsMax(2, binary ? ((ctx.simW * 18) >> 7) : ((ctx.simW * 28) >> 7)); // vortex core softening radius (sim cells)
  int32_t swirlDir = outward ? nsSinS8(orbitA >> 1) : 128; // oscillate swirl direction in Outward mode
  int32_t V = ((145 + ((SEGMENT.intensity * 240) >> 8)) * swirlDir) >> 7; // Lorentz swirl torque strength
  nsApplyLorentzSwirl(ctx, binary, orbitA, r0, r0 * r0, V, dtQ8);

  int32_t arms = nsClamp(2 + (((int32_t)SEGMENT.custom3 * 4 + 15) / 31), 2, 6); // map 5-bit Arms slider to 2..6
  int32_t cx = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7; // panel center in Q8 pixels
  int32_t sepLed = binary ? ctx.minDim * 56 : 0;         // binary core separation (~22% of minDim in Q8)
  int32_t ox = (nsCosS8(orbitA) * sepLed) >> 7;
  int32_t oy = (nsSinS8(orbitA) * sepLed) >> 7;
  int32_t armR = outward ? (ctx.minDim * 20) : (binary ? (ctx.minDim * 34) : (ctx.minDim * 64)); // emitter ring radius
  int32_t rad8 = nsClamp(((420 - arms * 20) * ctx.radScaleQ8) >> 8, 224, 1400);
  int32_t vArm = (ctx.velMagQ8 * (outward ? 160 : -190)) >> 8; // radial jet speed (outward vs inward)
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t g = 0; g < (binary ? 2 : 1); g++) {       // 1 core or 2 orbiting cores
    int32_t gx0 = binary ? (g ? cx - ox : cx + ox) : cx;
    int32_t gy0 = binary ? (g ? cy - oy : cy + oy) : cy;
    for (int32_t k = 0; k < arms; k++) {
      uint8_t a = (uint8_t)(armA + ((k * 256) / arms) + g * 48);
      int32_t ca = nsCosS8(a), sa = nsSinS8(a);
      uint32_t col = nsPal((uint8_t)(basePal + g * 128 + ((k * 256) / arms)));
      nsInjectQ8(ctx, gx0 + ((ca * armR) >> 7), gy0 + ((sa * armR) >> 7),
                 (ca * vArm) >> 7, (sa * vArm) >> 7, col, rad8, 210);
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_REACTOR[] PROGMEM =
  "NS Vortex Reactor@Speed,Vortex,Visc,Fade,Arms,Walls,Binary,Outward;!,!;!;2;sx=150,ix=170,c1=36,c3=16,o1=1,o2=1,o3=0";

// 9. NS Rayleigh Curtain
struct RayleighState {
  NsBaseState base;
  uint16_t t1Q8, t2Q8;                                   // primary & secondary curtain-wave phases (Q8)
};

static void mode_2D_rayleigh_curtain(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(RayleighState), false, false)) FX_FALLBACK_STATIC;
  RayleighState* st = reinterpret_cast<RayleighState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->t1Q8 = (uint16_t)(st->t1Q8 + ((520 * dtQ8) >> 8));
  st->t2Q8 = (uint16_t)(st->t2Q8 + ((860 * dtQ8) >> 8));
  uint8_t t1 = (uint8_t)(st->t1Q8 >> 8), t2 = (uint8_t)(st->t2Q8 >> 8);
  bool up = SEGMENT.check2;                              // check2=Rise (curtain rises from bottom instead of dripping from top)

  ctx.dmode = 1;                                         // bright dye experiences gravity/buoyancy
  int32_t gAmp = 75 + ((SEGMENT.intensity * 145) >> 8);  // Buoyancy slider
  ctx.gy = up ? -gAmp : gAmp;                            // negative = upward buoyancy, positive = downward gravity
  if (SEGMENT.check3) nsApplyCrosswind(ctx, up, t1, t2, dtQ8); // check3=Wind adds horizontal shear

  int32_t waves = nsClamp(2 + (((int32_t)SEGMENT.custom3 * 6 + 15) / 31), 2, 8); // map 5-bit Waves slider to 2..8
  int32_t band  = nsMax(2, (ctx.rows * 46) >> 8);        // base curtain reservoir thickness (~18% of height)
  int32_t a1    = nsMax(1, (ctx.rows * 16) >> 8);        // primary sine-wave depth amplitude
  int32_t a2    = nsMax(1, (ctx.rows * 9)  >> 8);        // secondary harmonic depth amplitude
  int32_t baseRate = 24 + ((SEGMENT.intensity * 42) >> 8);
  uint8_t rate  = (uint8_t)nsClamp((baseRate * (72 + ((dtQ8 * 184) >> 8))) >> 8, 4, 255); // blend rate into reservoir
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);
  int32_t sx1 = (256 * waves) / ctx.cols;                // spatial frequency of wave 1 (angle per column)
  int32_t sx2 = (256 * (waves + 3)) / ctx.cols;          // spatial frequency of wave 2
  int32_t palStepX_Q8 = (256 << 8) / ctx.cols;           // horizontal palette gradient step (Q8)
  int32_t palStepY_Q8 = (40  << 8) / ctx.rows;           // vertical palette gradient step (Q8)

  // Paint wavy dye reservoir along the top (or bottom when Rise is on) to seed Rayleigh-Taylor fingers
  int32_t palXAcc = 0;
  for (int32_t x = 0; x < ctx.cols; x++, palXAcc += palStepX_Q8) {
    int32_t yi = band
               + ((nsSinS8((uint8_t)(x * sx1 + t1)) * a1) >> 7)
               + ((nsSinS8((uint8_t)(x * sx2 - t2)) * a2) >> 7);
    int32_t lim = nsClamp(yi, 1, ctx.rows >> 1);         // cap reservoir at half height
    uint8_t palCol = up
      ? (uint8_t)(basePal + 70 + ((sin8_t((uint8_t)(x * 11 + t2)) * 120) >> 8))
      : (uint8_t)(basePal + (palXAcc >> 8));
    int32_t palYAcc = 0;
    for (int32_t yy = 0; yy < lim; yy++, palYAcc += palStepY_Q8) {
      int32_t y = up ? (ctx.rows - 1 - yy) : yy;
      uint32_t tgt = nsPal((uint8_t)(palCol + (palYAcc >> 8)));
      SEGMENT.setPixelColorXY((int)x, (int)y, color_blend(SEGMENT.getPixelColorXY(x, y), tgt, rate));
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_RAYLEIGH[] PROGMEM =
  "NS Rayleigh Curtain@Speed,Buoyancy,Visc,Fade,Waves,Walls,Rise,Wind;!,!;!;2;sx=150,ix=175,c1=34,c2=64,c3=12,o1=1,o2=0,o3=0";

// 10. NS Ink Ripples
struct RippleSlot {
  uint16_t xQ8, yQ8, ageQ8;                              // drop center (Q8 pixels) & lifetime counter (0 = free slot)
  uint8_t  pal;                                          // base palette index for this ripple
  int8_t   sgn;                                          // +1 = expand outward, -1 = implode inward
};
struct InkRipplesState {
  NsBaseState base;
  RippleSlot  r[4];                                      // up to 4 concurrent ripples
  int16_t     nextQ8;                                    // countdown timer until next drop spawns (Q8)
};

static void mode_2D_ink_ripples(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(InkRipplesState), false, false)) FX_FALLBACK_STATIC;
  InkRipplesState* st = reinterpret_cast<InkRipplesState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);
  uint8_t c3_8 = nsC3ToU8(SEGMENT.custom3);              // expand 5-bit Ring Size slider to 0..255

  st->nextQ8 = (int16_t)(st->nextQ8 - dtQ8);             // tick spawn timer
  if (st->nextQ8 <= 0) {
    for (int32_t s = 0; s < 4; s++) {
      if (st->r[s].ageQ8 == 0) {                         // claim first inactive slot
        st->r[s].xQ8   = (uint16_t)(ctx.marginQ8 + ((hw_random8() * ctx.spanX) >> 8));
        st->r[s].yQ8   = (uint16_t)(ctx.marginQ8 + ((hw_random8() * ctx.spanY) >> 8));
        st->r[s].ageQ8 = 1;                              // mark active
        st->r[s].pal   = (uint8_t)(basePal + (hw_random8() & 127));
        st->r[s].sgn   = (SEGMENT.check3 && (hw_random8() & 1)) ? -1 : 1; // check3=Implode randomly reverses jets
        break;
      }
    }
    st->nextQ8 = (int16_t)(nsClamp(36 - ((SEGMENT.intensity * 30) >> 8), 5, 36) << 8); // higher Drop Rate = shorter wait
  }

  int32_t maxR = (ctx.minDim * 52 * (85 + (((int32_t)c3_8 * 135) >> 8))) >> 8; // max ring radius in Q8 pixels
  int32_t rad8 = nsClamp(((310 + (((int32_t)c3_8 * 165) >> 8)) * ctx.radScaleQ8) >> 8, 200, 1200);

  for (int32_t s = 0; s < 4; s++) {
    if (st->r[s].ageQ8 == 0) continue;
    if (st->r[s].ageQ8 >= 2560) { st->r[s].ageQ8 = 0; continue; } // expire after 10.0 Q8 time units
    int32_t fQ8 = (int32_t)st->r[s].ageQ8 / 10;          // normalized progress 0..255
    int32_t r8  = 128 + ((maxR * fQ8) >> 8);             // expanding ring radius in Q8 pixels
    int32_t env = sin8_t((uint8_t)(fQ8 >> 1));           // half-sine velocity envelope (peaks mid-life)
    int32_t sp  = (((ctx.velMagQ8 * 320) >> 8) * (80 + ((env * 175) >> 8))) >> 8;

    for (int32_t k = 0; k < 6; k++) {                    // 6 nozzles evenly around the ring
      uint8_t a  = (uint8_t)(k * 43 + s * 17);           // nozzle azimuth (~60 deg spacing)
      uint8_t fA = (uint8_t)(a + (st->r[s].sgn < 0 ? 128 : 0) + (SEGMENT.check2 ? 40 : 0)); // +128=inward, +40=Spin swirl
      uint32_t col = nsPal((uint8_t)(st->r[s].pal + k * 14));
      nsInjectQ8(ctx, st->r[s].xQ8 + ((nsCosS8(a) * r8) >> 7), st->r[s].yQ8 + ((nsSinS8(a) * r8) >> 7),
                 (nsCosS8(fA) * sp) >> 7, (nsSinS8(fA) * sp) >> 7, col, rad8, 200);
    }
    st->r[s].ageQ8 = (uint16_t)(st->r[s].ageQ8 + dtQ8);
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_INK_RIPPLES[] PROGMEM =
  "NS Ink Ripples@Speed,Drop Rate,Visc,Fade,Ring Size,Walls,Spin,Implode;!,!;!;2;sx=155,ix=155,c1=28,c3=15,o1=1,o2=0,o3=0";

// 11. NS Plasma Ribbon
struct PlasmaRibbonState {
  NsBaseState base;
  uint16_t t1Q8, t2Q8;                                   // ribbon sweep phase & shear-twist phase (Q8)
};

static void mode_2D_plasma_ribbon(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(PlasmaRibbonState), false, false)) FX_FALLBACK_STATIC;
  PlasmaRibbonState* st = reinterpret_cast<PlasmaRibbonState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->t1Q8 = (uint16_t)(st->t1Q8 + ((580 * dtQ8) >> 8));
  st->t2Q8 = (uint16_t)(st->t2Q8 + ((940 * dtQ8) >> 8));
  uint8_t t1 = (uint8_t)(st->t1Q8 >> 8), t2 = (uint8_t)(st->t2Q8 >> 8);

  if (SEGMENT.check2) {                                  // check2=Aurora enables upward buoyancy
    ctx.dmode = 1;
    ctx.gy = -(55 + ((SEGMENT.intensity * 75) >> 8));
  }

  int32_t ribs = 1 + (SEGMENT.custom3 >> 3); // 1..4 ribbons across 0..31
  int32_t cx = (ctx.cols - 1) << 7, cy = (ctx.rows - 1) << 7; // panel center in Q8 pixels
  int32_t sX = cx - ctx.marginQ8, sY = cy - ctx.marginQ8;     // usable half-spans from center
  int32_t rad8 = nsClamp(((490 - ribs * 26) * ctx.radScaleQ8) >> 8, 250, 1450);
  int32_t spd  = (ctx.velMagQ8 * (145 + ((SEGMENT.intensity * 195) >> 8))) >> 8; // Shear Twist slider scales jet speed
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t r = 0; r < ribs; r++) {
    uint8_t ph  = (uint8_t)(t1 + ((r * 256) / ribs));    // staggered sweep phase per ribbon
    uint8_t ph2 = (uint8_t)(t2 + r * 64);                // secondary modulation phase
    int32_t gx, gy, vx, vy;
    if (SEGMENT.check3) {                                // check3=Figure-8 Lissajous path (sin(ph), sin(2*ph))
      gx = cx + ((nsSinS8(ph) * ((sX * 220) >> 8)) >> 7);
      gy = cy + ((nsSinS8((uint8_t)(ph << 1)) * ((sY * 195) >> 8)) >> 7);
      int32_t tx = nsCosS8(ph), ty = nsCosS8((uint8_t)(ph << 1)), tw = nsSinS8(ph2); // path tangent & perpendicular twist
      vx = (((tx * 160 - ty * tw) >> 8) * spd) >> 7;
      vy = (((ty * 160 + tx * tw) >> 8) * spd) >> 7;
    } else {                                             // default: horizontal weaving ribbons
      int32_t yB = SEGMENT.check2
        ? (((ctx.rows * (175 - r * 24)) >> 8) << 8)      // Aurora: stack ribbons near lower half so plumes rise
        : ((((2 * r + 1) * (ctx.rows << 8)) / (2 * ribs)) - 128); // evenly spaced rows in Q8 pixels
      gx = cx + ((nsSinS8(ph) * ((sX * 225) >> 8)) >> 7);
      gy = nsClamp(yB + ((nsSinS8(ph2) * (ctx.rows * 28)) >> 7), ctx.marginQ8, ((ctx.rows - 1) << 8) - ctx.marginQ8);
      vx = (nsCosS8(ph) * spd) >> 7;
      vy = ((nsSinS8((uint8_t)(ph2 + 64)) * spd) >> 8) - (SEGMENT.check2 ? (spd >> 1) : 0); // upward bias in Aurora mode
    }
    uint32_t col = nsPal((uint8_t)(basePal + ((r * 256) / ribs) + (sin8_t(ph2) >> 3)));
    nsInjectQ8(ctx, gx, gy, vx, vy, col, rad8, 245);
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_PLASMA_RIBBON[] PROGMEM =
  "NS Plasma Ribbon@Speed,Shear Twist,Visc,Fade,Ribbons,Walls,Aurora,Figure-8;!,!;!;2;sx=145,ix=165,c1=34,c3=17,o1=1,o2=1,o3=1";

// 12. NS Lava Cauldron
struct LavaCauldronState {
  NsBaseState base;
  uint16_t t1Q8, t2Q8;                                   // sway/eruption phase & burner-boil phase (Q8)
};

static void mode_2D_lava_cauldron(void) {
  NsContext ctx;
  if (!nsInit(ctx, sizeof(LavaCauldronState), false, false)) FX_FALLBACK_STATIC;
  LavaCauldronState* st = reinterpret_cast<LavaCauldronState*>(SEGENV.data);
  int32_t dtQ8 = nsStepSpeed(ctx, &st->base, SEGMENT.speed);
  st->t1Q8 = (uint16_t)(st->t1Q8 + ((420 * dtQ8) >> 8));
  st->t2Q8 = (uint16_t)(st->t2Q8 + (((380 + ((SEGMENT.intensity * 360) >> 8)) * dtQ8) >> 8)); // boil rate scales with Heat
  uint8_t t1 = (uint8_t)(st->t1Q8 >> 8), t2 = (uint8_t)(st->t2Q8 >> 8);

  ctx.dmode = 1;                                         // bright lava rises via buoyancy
  ctx.gy = -(125 + ((SEGMENT.intensity * 145) >> 8));    // upward buoyancy from Heat slider
  if (SEGMENT.check2) nsApplyConvectionRolls(ctx, 96 + ((SEGMENT.intensity * 68) >> 8), dtQ8); // check2=Convect

  int32_t burners = nsClamp(2 + (((int32_t)SEGMENT.custom3 * 4 + 15) / 31), 2, 6); // map 5-bit Burners slider to 2..6
  int32_t cx   = (ctx.cols - 1) << 7;                    // horizontal center in Q8 pixels
  int32_t maxX = ((ctx.cols - 1) << 8) - ctx.marginQ8;   // rightmost safe burner X
  int32_t maxY = ((ctx.rows - 1) << 8) - ctx.marginQ8;   // bottom floor Y
  int32_t rad8 = nsClamp((680 * ctx.radScaleQ8) >> 8, 300, 1850);
  uint8_t thresh  = (uint8_t)(165 - ((SEGMENT.intensity * 115) >> 8)); // burner duty threshold (more Heat = more active)
  uint8_t basePal = (uint8_t)(st->base.colorPhaseQ8 >> 8);

  for (int32_t i = 0; i < burners; i++) {
    uint8_t ph = (uint8_t)(t2 + ((i * 256) / burners));
    if (sin8_t(ph) < thresh) continue;                   // burner pauses between boils
    int32_t sway = (nsSinS8((uint8_t)(t1 + i * 59)) * (ctx.cols * 48)) >> 7;
    int32_t bx   = nsClamp((((2 * i + 1) * (ctx.cols << 8)) / (2 * burners)) - 128 + sway, ctx.marginQ8, maxX);
    int32_t vy   = -((ctx.velMagQ8 * 175) >> 8);         // upward bubble push
    int32_t vx   = (nsSinS8((uint8_t)(t1 + i * 97)) * (ctx.velMagQ8 >> 3)) >> 7;
    uint32_t col = nsPal((uint8_t)(basePal + ((i * 256) / burners)));
    nsInjectQ8(ctx, bx, maxY, vx, vy, col, rad8, 235);
  }

  if (SEGMENT.check3) {                                  // check3=Erupt adds periodic strong central geyser
    int32_t surge = nsSinS8(t1);
    if (surge > 48) {                                    // fire only during top crest of sine wave
      int32_t vy = -((ctx.velMagQ8 * (205 + (surge - 48) * 3)) >> 8); // stronger upward blast as surge peaks
      int32_t vx = (nsSinS8((uint8_t)(t2 << 1)) * (ctx.velMagQ8 >> 2)) >> 7;
      uint32_t col = nsPal((uint8_t)(basePal + 32));
      nsInjectQ8(ctx, cx + ((nsSinS8(t1 >> 1) * (ctx.cols * 20)) >> 7), maxY, vx, vy, col, (rad8 * 5) >> 2, 245);
    }
  }
  nsStepSolver(ctx, &st->base, SEGMENT.custom1, SEGMENT.custom2);
}
static const char _data_FX_MODE_NS_LAVA_CAULDRON[] PROGMEM =
  "NS Lava Cauldron@Speed,Heat,Visc,Fade,Burners,Walls,Convect,Erupt;!,!;!;2;sx=130,ix=175,c1=68,c3=14,o1=1,o2=1,o3=0";
// AI: end



/////////////////////
//  UserMod Class  //
/////////////////////

class UserFxUsermod : public Usermod {
 private:
 public:
  void setup() override {
    strip.addEffect(255, &mode_diffusionfire, _data_FX_MODE_DIFFUSIONFIRE);
    strip.addEffect(255, &mode_spinning_wheel, _data_FX_MODE_SPINNINGWHEEL);
    strip.addEffect(255, &mode_2D_lavalamp, _data_FX_MODE_2D_LAVALAMP);
    strip.addEffect(255, &mode_2D_magma, _data_FX_MODE_2D_MAGMA);
    strip.addEffect(255, &mode_ants, _data_FX_MODE_ANTS);
    strip.addEffect(255, &mode_2D_perlinscape, _data_FX_MODE_2D_PERLINSCAPE);
    strip.addEffect(255, &mode_dissolveplus, _data_FX_MODE_DISSOLVEPLUS);
    strip.addEffect(255, &mode_2D_jackolantern, _data_FX_MODE_2D_JACKOLANTERN);
    strip.addEffect(255, &mode_2D_navier_ink, _data_FX_MODE_NS_NAVIER_INK);
    strip.addEffect(255, &mode_2D_biolum_wake, _data_FX_MODE_NS_BIOLUM_WAKE);
    strip.addEffect(255, &mode_2D_spiral_galaxy, _data_FX_MODE_NS_SPIRAL_GALAXY);
    strip.addEffect(255, &mode_2D_magnetic_dipoles, _data_FX_MODE_NS_DIPOLES);
    strip.addEffect(255, &mode_2D_thermal_rift, _data_FX_MODE_NS_THERMAL_RIFT);
    strip.addEffect(255, &mode_2D_jet_collider, _data_FX_MODE_NS_JET_COLLIDER);
    strip.addEffect(255, &mode_2D_kaleido_ink, _data_FX_MODE_NS_KALEIDO_INK);
    strip.addEffect(255, &mode_2D_vortex_reactor, _data_FX_MODE_NS_REACTOR);
    strip.addEffect(255, &mode_2D_rayleigh_curtain, _data_FX_MODE_NS_RAYLEIGH);
    strip.addEffect(255, &mode_2D_ink_ripples, _data_FX_MODE_NS_INK_RIPPLES);
    strip.addEffect(255, &mode_2D_plasma_ribbon, _data_FX_MODE_NS_PLASMA_RIBBON);
    strip.addEffect(255, &mode_2D_lava_cauldron, _data_FX_MODE_NS_LAVA_CAULDRON);

    ////////////////////////////////////////
    //  add your effect function(s) here  //
    ////////////////////////////////////////

    // use id=255 for all custom user FX (the final id is assigned when adding the effect)

    // strip.addEffect(255, &mode_your_effect, _data_FX_MODE_YOUR_EFFECT);
    // strip.addEffect(255, &mode_your_effect2, _data_FX_MODE_YOUR_EFFECT2);
    // strip.addEffect(255, &mode_your_effect3, _data_FX_MODE_YOUR_EFFECT3);
  }


  ///////////////////////////////////////////////////////////////////////////////////////////////
  //  If you want configuration options in the usermod settings page, implement these methods  //
  ///////////////////////////////////////////////////////////////////////////////////////////////

  // void addToConfig(JsonObject& root) override
  // {
  //   JsonObject top = root.createNestedObject(FPSTR("User FX"));
  //   top["myConfigValue"] = myConfigValue;
  // }
  // bool readFromConfig(JsonObject& root) override
  // {
  //   JsonObject top = root[FPSTR("User FX")];
  //   bool configComplete = !top.isNull();
  //   configComplete &= getJsonValue(top["myConfigValue"], myConfigValue);
  //   return configComplete;
  // }

  void loop() override {} // nothing to do in the loop
  uint16_t getId() override { return USERMOD_ID_USER_FX; }
};

static UserFxUsermod user_fx;
REGISTER_USERMOD(user_fx);
