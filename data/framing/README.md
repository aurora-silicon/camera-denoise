# Face detection model for Center Stage framing

`face_detection_yunet_2023mar.onnx` is YuNet, the face detector from the
OpenCV model zoo (https://github.com/opencv/opencv_zoo, directory
`models/face_detection_yunet`, last changed in commit f12e127 "update yunet to
v2 (#151)", 2023-06-06). It is MIT licensed, Copyright (c) 2020 Shiqi Yu; the
licence text is in `LICENSE.yunet` next to it.

- Source: https://media.githubusercontent.com/media/opencv/opencv_zoo/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx
  (the repository stores it with Git LFS; this is the resolved file, not the pointer)
- Size: 232589 bytes
- SHA-256: `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4`
  (also in `face_detection_yunet_2023mar.onnx.sha256`, checked by `meson test`)

The framing plugin runs it through OpenCV's `cv::FaceDetectorYN` and installs it
with its licence to `<datadir>/aurora-camera-denoise/framing/`. No other model
or data is used.
