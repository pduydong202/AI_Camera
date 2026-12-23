# AI Camera · IDAL

Firefly xử lý RTSP tại biên. OptiPlex lưu clip, ảnh và dữ liệu tìm kiếm.

| Tầng | Đầu vào và đầu ra |
| --- | --- |
| L0 | Nhiệt độ SoC và RAM → điều chỉnh FPS phân tích, lấy mẫu YOLO và thu hồi bộ nhớ trống trong tiến trình |
| L2 | Khung phân tích → mặt nạ chuyển động sau MOG2, lọc lặp và TAWL |
| L2.5 | Chuyển động hợp lệ → sự kiện và bộ đệm video nén gốc |
| L3 tùy chọn | Vùng chuyển động → YOLO, quyết định duyệt, ảnh đại diện và vector Re-ID nếu bật |
| L4 | Clip fMP4 và ảnh có cùng mã sự kiện → bộ nhận HTTP và trạng thái giao nhận |

## Chạy hệ thống

1. Khởi động [bộ nhận OptiPlex](event_receiver/README.md).
2. Cấu hình [Firefly](motion_filter_firefly/README.md) và chạy `bash run.sh --dry-run` trước khi mở camera.
3. Trên laptop có demo, mở `demo/start.cmd` rồi chọn **Sự kiện**. Demo và cấu hình riêng nằm ngoài Git.

## Kiểm thử trên Linux hoặc WSL

Cần C++17, CMake, pkg-config, OpenCV, libcurl, GStreamer (dev, tools, good, bad), FFmpeg và Python 3.10+. Cài `faiss-cpu==1.12.0` nếu muốn chạy cả kiểm thử tìm kiếm.

```bash
bash motion_filter_firefly/check.sh
bash motion_filter_wsl/check_wsl.sh
bash motion_filter_wsl/build_wsl.sh
```

Để thử video có sẵn, chạy `bash run_wsl.sh /path/to/video.mp4` trong `motion_filter_wsl/`. Các tên mặt nạ L1, L2, L3 lần lượt chỉ MOG2, lọc lặp và lọc mưa trong IDAL L2. Bài thử này không đo tải NPU.
