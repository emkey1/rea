# Tutorial: a Graphics Program in Rea

This tutorial goes through `multibouncingballs`, a program in which ninety balls bounce
off the walls and off one another: how to run it, and what each part of it does. It is
`examples/sdl/multibouncingballs` in this repository and
`Examples/rea/sdl/multibouncingballs` in [PSCAL](https://github.com/emkey1/pscal). The
[language reference](rea_language_reference.md) has the rules behind it.

## Run it

The program needs a build with SDL, as PSCAL's is:

```sh
cmake -B build
cmake --build build --target rea
build/bin/rea Examples/rea/sdl/multibouncingballs
```

A window opens; `Q` ends the program. In PSCAL's iOS and Mac apps the example is there
already. On a machine without a screen `SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy` in
front of the command lets it run all the same.

## What the parts do

<!-- quotes ../examples/sdl/multibouncingballs -->

The program has two classes: a `Ball` knows its place, speed and look, and `BallsApp` has
the window, the balls and the main loop. (`myself` is the object that a method was called
for. `my` is the same word, shorter.)

### `Ball`

#### Constants and fields

```rea
const float WallBoost = 1.15;
const float MinSpeed = 0.9;
const float MaxSpeed = 12.0;
float x;
float y;
float dx;
float dy;
float mass;
int radius;
int r;
int g;
int b;
bool active;
```

- The constants belong to the class: `WallBoost` makes a ball a little faster at each
  wall, and its speed stays between the other two.
- `x` and `y` are the middle of the ball, `dx` and `dy` its speed in pixels per picture.
- `mass` counts in collisions, `radius` is the size, `r`, `g` and `b` the color.

A field is declared with a type and a name, as a variable is. Each ball has its own.

#### `init`

```rea
Ball init(int w, int h, float minSpeed, float maxSpeed) {
  myself.radius = 8 + random(13);
  myself.x = myself.radius + random(w - 2 * myself.radius);
  myself.y = myself.radius + random(h - 2 * myself.radius);
  int speedRange = trunc(maxSpeed - minSpeed + 1);
  float speed = minSpeed + random(speedRange);
  // sin() and cos() take radians.
  float angle = random(360) * 3.14159265 / 180.0;
  myself.dx = cos(angle) * speed / 60.0;
  myself.dy = sin(angle) * speed / 60.0;
  if ((abs(myself.dx) < 0.1) && (abs(myself.dy) < 0.1)) {
    myself.dx = (minSpeed / 60.0) * 0.707;
    myself.dy = (minSpeed / 60.0) * 0.707;
  }
  myself.r = random(206) + 50;
  myself.g = random(206) + 50;
  myself.b = random(206) + 50;
  myself.mass = myself.radius * myself.radius;
  myself.active = true;
  return myself;
}
```

Gives the ball a random size, place, direction and color. `random(13)` is a whole number
from 0 to 12. The place is chosen so that the ball is inside the window. The speed comes
in pixels per second; divided by 60 it is pixels per picture. A ball that would hardly
move gets a small speed.

The method returns the ball itself, so that the caller can write
`balls[i] = b.init(...)`. A whole number can be put into a `float`; `trunc` cuts a
`float` down to a whole number.

#### `clampSpeed` and `move`

```rea
void clampSpeed() {
  if (myself.dx > MaxSpeed) myself.dx = MaxSpeed;
  if (myself.dx < -MaxSpeed) myself.dx = -MaxSpeed;
  if (myself.dy > MaxSpeed) myself.dy = MaxSpeed;
  if (myself.dy < -MaxSpeed) myself.dy = -MaxSpeed;
}

void move(int maxX, int maxY) {
  myself.x = myself.x + myself.dx;
  myself.y = myself.y + myself.dy;
  if ((myself.x - myself.radius) < 0) {
    myself.x = myself.radius;
    myself.dx = -myself.dx * WallBoost;
    if (myself.dx <= 0.0) myself.dx = MinSpeed;
    myself.clampSpeed();
  } else if ((myself.x + myself.radius) > maxX) {
    myself.x = maxX - myself.radius;
    myself.dx = -myself.dx * WallBoost;
    if (myself.dx >= 0.0) myself.dx = -MinSpeed;
    myself.clampSpeed();
  }
  if ((myself.y - myself.radius) < 0) {
    myself.y = myself.radius;
    myself.dy = -myself.dy * WallBoost;
    if (myself.dy <= 0.0) myself.dy = MinSpeed;
    myself.clampSpeed();
  } else if ((myself.y + myself.radius) > maxY) {
    myself.y = maxY - myself.radius;
    myself.dy = -myself.dy * WallBoost;
    if (myself.dy >= 0.0) myself.dy = -MinSpeed;
    myself.clampSpeed();
  }
}
```

`move` adds the speed to the place. If the ball is over an edge then, it is put back to
it and its speed turned around, a little faster than before.

`if` without braces covers one statement, `else if` asks further.

#### `draw`

```rea
void draw() {
  setrgbcolor(myself.r, myself.g, myself.b);
  fillcircle(trunc(myself.x), trunc(myself.y), myself.radius);
}
```

Chooses the color and fills a circle. Both are built-in functions of the virtual machine;
they need no import. Upper and lower case make no difference: `SetRGBColor` is the same.

### `BallsApp`

#### Constants and fields

```rea
const int WindowWidth = 1280;
const int WindowHeight = 1024;
const int TargetFPS = 60;
const int NumBalls = 90;
const float MaxInitialSpeed = 250.0;
const float MinInitialSpeed = 80.0;

// Frame delay in milliseconds for the desired frame rate.
int FrameDelay;
Ball balls[NumBalls + 1];
int maxX;
int maxY;
bool quit;
```

A constant can be the size of an array. Indexes begin at 0; this program begins to count
its balls at 1 and has one place more for that.

#### `init`

```rea
void init() {
  int screenWidth = WindowWidth;
  int screenHeight = WindowHeight;
  if (getscreensize(screenWidth, screenHeight)) {
    if (screenWidth < 640) screenWidth = 640;
    if (screenHeight < 480) screenHeight = 480;
  } else {
    screenWidth = WindowWidth;
    screenHeight = WindowHeight;
  }
  initgraph(screenWidth, screenHeight, "Multi Bouncing Balls in Rea");
  randomize();
  myself.maxX = getmaxx();
  myself.maxY = getmaxy();
  myself.FrameDelay = trunc(1000.0 / float(TargetFPS));
  int i = 1;
  while (i <= NumBalls) {
    Ball b = new Ball();
    myself.balls[i] = b.init(myself.maxX + 1, myself.maxY + 1, MinInitialSpeed, MaxInitialSpeed);
    i = i + 1;
  }
  myself.quit = false;
}
```

Asks for the size of the screen, opens a window, and makes the balls. `getscreensize`
writes its answer into the two variables, and says whether it could.

`new Ball()` makes an object. The array holds references to such objects, which are `nil`
until something is put there. `float(TargetFPS)` makes a `float` of a whole number.

#### `handleCollisions`

```rea
void handleCollisions() {
  int i = 1;
  while (i <= NumBalls) {
    if (myself.balls[i].active) {
      int j = i + 1;
      while (j <= NumBalls) {
        if (myself.balls[j].active) {
          float distSq = (myself.balls[i].x - myself.balls[j].x) * (myself.balls[i].x - myself.balls[j].x) +
                         (myself.balls[i].y - myself.balls[j].y) * (myself.balls[i].y - myself.balls[j].y);
          float sumR = myself.balls[i].radius + myself.balls[j].radius;
          float sumR2 = sumR * sumR;
          if (distSq <= sumR2) {
            float dist = sqrt(distSq);
            if (dist == 0.0) dist = 0.001;
            float nx = (myself.balls[j].x - myself.balls[i].x) / dist;
            float ny = (myself.balls[j].y - myself.balls[i].y) / dist;
            float tx = -ny;
            float ty = nx;
            float v1x = myself.balls[i].dx;
            float v1y = myself.balls[i].dy;
            float v2x = myself.balls[j].dx;
            float v2y = myself.balls[j].dy;
            float v1n = v1x * nx + v1y * ny;
            float v1t = v1x * tx + v1y * ty;
            float v2n = v2x * nx + v2y * ny;
            float v2t = v2x * tx + v2y * ty;
            float m1 = myself.balls[i].mass;
            float m2 = myself.balls[j].mass;
            float new_v1n = (v1n * (m1 - m2) + 2 * m2 * v2n) / (m1 + m2);
            float new_v2n = (v2n * (m2 - m1) + 2 * m1 * v1n) / (m1 + m2);
            myself.balls[i].dx = new_v1n * nx + v1t * tx;
            myself.balls[i].dy = new_v1n * ny + v1t * ty;
            myself.balls[j].dx = new_v2n * nx + v2t * tx;
            myself.balls[j].dy = new_v2n * ny + v2t * ty;
            myself.balls[i].clampSpeed();
            myself.balls[j].clampSpeed();
            float overlap = sumR - dist;
            if (overlap > 0.0) {
              myself.balls[i].x = myself.balls[i].x - (overlap / 2.0) * nx;
              myself.balls[i].y = myself.balls[i].y - (overlap / 2.0) * ny;
              myself.balls[j].x = myself.balls[j].x + (overlap / 2.0) * nx;
              myself.balls[j].y = myself.balls[j].y + (overlap / 2.0) * ny;
            }
          }
        }
        j = j + 1;
      }
    }
    i = i + 1;
  }
}
```

Looks at each pair of balls once: the inner loop begins behind the outer one. Two balls
touch if the distance of their middles isn't greater than both radii together; comparing
the squares saves a square root for all the others. Then their speeds along the line
between them are exchanged, by their masses, and they are moved apart so that they don't
stick to each other.

`myself.balls[i].x` goes through a field, an element of an array and a field of that
object, and can be assigned like a variable.

#### `update` and `draw`

```rea
void update() {
  int i = 1;
  while (i <= NumBalls) {
    if (myself.balls[i].active) myself.balls[i].move(myself.maxX, myself.maxY);
    i = i + 1;
  }
  myself.handleCollisions();
}

void draw() {
  cleardevice();
  int i = 1;
  while (i <= NumBalls) {
    if (myself.balls[i].active) myself.balls[i].draw();
    i = i + 1;
  }
  updatescreen();
}
```

One picture: move all balls, then clear the window, draw them and show the result.
`updatescreen()` is what makes the drawing visible.

A method calls another one of its own object as `myself.handleCollisions()`; without
`myself.` it would be a function outside of the class.

#### `run`

```rea
void run() {
  myself.init();
  writeln("Multi Bouncing Balls... Press Q to quit.");
  while (!myself.quit) {
    if (quitrequested()) {
      myself.quit = true;
      break;
    }
    int keyCode = pollkeyany();
    while (keyCode != 0) {
      if (keyCode == 'q' || keyCode == 'Q') {
        myself.quit = true;
        break;
      }
      keyCode = pollkeyany();
    }
    if (myself.quit) break;
    myself.update();
    myself.draw();
    graphloop(myself.FrameDelay);
  }
  closegraph();
  writeln("Demo finished.");
}
```

The main loop. It ends when the window is closed (`quitrequested()`) or `Q` was pressed:
`pollkeyany()` gives the next key, or 0 if there is none. `graphloop` waits for the given
number of milliseconds and lets the system deal with the window. `break` leaves the
innermost loop only, so the loop around it asks `quit` again.

### Where it begins

```rea
BallsApp app = new BallsApp();
app.run();
```

What stands outside functions and classes runs when the program starts.

## Next steps

Change `NumBalls` or the speeds, or add something of your own to `update()`.
`examples/sdl/multibouncingballs_3d` is the same idea in a box with three dimensions: the
built-in function `BouncingBalls3DStepUltraAdvanced` moves the balls there.

When something doesn't do what you expect, the
[programmer's guide](rea_programmers_guide.md#3-finding-errors) says how to look at the
instructions that a program runs.
