#pragma once

struct AnimationComponent {
  double frameTimer = 0.0;
  int numFrames;
  int currentFrame = 1;
  int frameRateSpeed;
  bool shouldLoop;
  bool isFinished = false;

  explicit AnimationComponent(const int t_numFrames = 1, const int t_frameRateSpeed = 1, const bool t_shouldLoop = true)
      : numFrames(t_numFrames), frameRateSpeed(t_frameRateSpeed), shouldLoop(t_shouldLoop) {}
};
