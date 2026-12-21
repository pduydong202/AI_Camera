# Firefly RK3588

Chạy trong `motion_filter_firefly/` trên Linux ARM64. Cần C++17, CMake, Ninja, pkg-config, Python 3.10+, OpenCV, libcurl, GStreamer, MPP và RGA. Lần build đầu cần mạng để tạo plugin MPP riêng.

## Cấu hình và chạy

1. Nếu chưa có `.env`, sao chép `.env.example` rồi điền RTSP, `VIDEO_SERVER_URL` và `VIDEO_SERVER_TOKEN`.
2. Sửa `cameras` trong [config.yaml](config.yaml). Mỗi camera có ID riêng và `url_env` khớp một khóa trong `.env`. Mẫu có một camera, L3 tắt.
3. Để bật YOLO, cài RKNN Runtime và header, đặt model INT8 vào `layer3_model_path`, bật `layer3_vehicle_enabled: 1` và chạy `cmake -S . -B build -DMOTION_LAYER3_RKNN=ON` trước khi build.

```bash
bash build.sh
bash run.sh --dry-run
bash run.sh --seconds 180
```

`--dry-run` chỉ kiểm tra kế hoạch. Bỏ `--seconds` để chạy đến khi nhấn Ctrl+C.

## AI và giao nhận

- `layer3_sample_fps` mặc định 5. YOLO xét vùng chuyển động đã gộp các cụm gần nhau. Nếu chưa khớp và ngoài vùng còn ít nhất 16 pixel hợp lệ, YOLO thử thêm một lần trên toàn khung.
- Với HTTP, clip bắt đầu từ khung khóa trước hoặc tại mẫu được duyệt. L4 có thể rút ngắn phần trước sự kiện để vừa bộ đệm. Khi không có khung khóa phù hợp, xem `no_fitting_keyframe`.
- `layer3_snapshot_enabled: 1` gửi ảnh JPEG tối đa 45.000 byte. Bật `layer3_save_rejected` khi cần lưu clip loại để chẩn đoán, theo dõi dung lượng ổ đĩa.

## Re-ID ô tô tùy chọn

Cần hnswlib 0.8.0, OpenCV DNN và model RKNN đúng loại. Trên máy chuyển đổi có RKNN Toolkit2, tạo model từ ONNX RGB gốc của Open Model Zoo vehicle-reid-0001 bằng `python tools/build_osnet_rknn.py --vehicle-onnx /path/to/model.onnx --output osnet-vehicle-veri776-rk3588-dwconv.rknn`.

Chép model vào `models/`. Trước khi build, chạy `cmake -S . -B build -DMOTION_LAYER3_RKNN=ON -DMOTION_LAYER3_REID=ON -DHNSWLIB_INCLUDE_DIR=/path/to/hnswlib-0.8.0`. Bật YOLO, HTTP, ảnh và đặt các khóa sau trong YAML.

```yaml
layer3_reid_enabled: 1
layer3_reid_target: "car"
layer3_reid_model_path: "models/osnet-vehicle-veri776-rk3588-dwconv.rknn"
layer3_reid_model_id: "osnet-vehicle-veri776-rk3588-dwconv-v1"
```

Re-ID hỗ trợ tìm kiếm. Quyết định gửi clip dựa trên YOLO và mặt nạ cùng khung hình.

## Theo dõi

Trong `logs/<phiên>/`, xem `run_health.txt`, `delivery_events.csv` và `system_summary.txt`. Mặc định trạng thái mỗi 10 giây, CPU/NPU mỗi 5 giây, kiểm tra lưu trữ mỗi 60 giây. `npu_read_ok=0` nghĩa là thiếu số đo. Nếu sudo thất bại, phiên hiện tại chỉ thử đọc trực tiếp.
