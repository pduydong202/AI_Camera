# Firefly RK3588

## L4 Store-and-Forward

Mặc định cấu hình cũ vẫn gửi HTTP trực tiếp. Khi triển khai hàng đợi, cập nhật bộ nhận trước. Kiểm tra `/health` có `l4_receipt_version=1`. Giữ `record_destination: "http"` và đặt `l4_store_forward_enabled: 1` trong cấu hình máy. Cần Python 3.10+, Linux và phân vùng hỗ trợ flock, posix_fallocate và fsync thư mục.

Tạo trước thư mục `l4_spool_root` trên phân vùng bền vững, chỉ cho tài khoản dịch vụ truy cập (0700). Mỗi camera ghi fMP4 và JPEG kèm metadata/Re-ID thành các mục riêng. Sau khi đồng bộ và đổi tên từ `.part` thành `.ready`, trạng thái camera là `queued`. Thời gian `captured_utc` là lúc Firefly bắt đầu ghi từng phần sau khi duyệt. Mất điện trước khi chốt vẫn có thể làm hỏng mục đang ghi.

Chạy một tiến trình `bash run.sh --forward-only` cho cả máy và `bash run.sh` cho các camera. Trình gửi tự đọc lại mọi phiên cũ. Khi mất ACK, nó hỏi biên nhận video và so SHA-256 trước remux. Ảnh được gửi lại nguyên metadata và JPEG. Chỉ các mục đã xác nhận đúng mới được dọn. Mục xung đột hoặc đang ghi dở quá 60 giây khi writer đã dừng sẽ được cách ly. Không tự xóa mục cách ly.

Khi lỗi kết nối, trình gửi tạm dừng tải tệp và dùng chung một yêu cầu `GET /health` cho cả hàng đợi. Khoảng chờ giữa các lần thử tăng dần đến tối đa 5 giây, mỗi lần thăm dò có timeout tối đa 2 giây. Khi nhận `status=ok`, trình gửi thử một mục. Sau khi xác nhận biên nhận hoặc ACK hợp lệ, nó mới chạy lại đủ số luồng. Xem các dòng `[L4 NETWORK]` để phân biệt `offline`, `reachable`, `online` và `deferred`. Thời gian nhận ACK còn phụ thuộc đường truyền và xử lý tệp. Lỗi xác thực, máy chủ quá tải và HTTP `Retry-After` có thời gian chờ riêng.

Các unit mẫu `idal-forwarder@.service` và `idal-camera@.service` dùng tài khoản sau dấu @ và đường dẫn `/home/<user>/AI_Camera/motion_filter_firefly`. Máy phải gắn `/userdata`. Sau khi cấu hình, cài hai unit vào `/etc/systemd/system/`, chạy `sudo systemctl daemon-reload` rồi `sudo systemctl enable --now idal-forwarder@$USER.service idal-camera@$USER.service`. Không chạy thêm launcher thủ công khi dịch vụ hoạt động.

Dùng `journalctl -u idal-forwarder@$USER.service` để xem `status=ready`, retry, tuổi hàng đợi và mức dùng. `delivery_events.csv` lưu kết quả ghi ở camera. Đối soát với log trình gửi bằng camera, session, event và kind. Cảnh báo ở 70% và 90% của mức 8 GiB dùng chung. Chừa 10 GiB trống cho hệ thống. Mục mới có thể không ghi được khi hết hạn mức. Cần theo dõi dung lượng cả máy chủ vì L4 không tự xoá kho sự kiện ở trung tâm.

Mỗi thư mục đệm gắn với URL lần đầu chạy trình gửi. Giữ IP hoặc DNS ổn định. Nếu đổi đích, đối soát hàng tồn với máy cũ và dùng thư mục mới cho đích mới. Khi quay lui, cho phép trình gửi vét hết hàng cũ trước khi tắt chế độ lưu đệm. Chạy `python3 -B tests/test_l4_forwarder.py` và `bash tools/check_l4_spool.sh` để kiểm tra riêng.

Chạy `bash tools/check_l4_full.sh` trên Linux để kiểm tra hạn mức 64 MiB trong thư mục tạm riêng. Có thể truyền đường dẫn tuyệt đối tới thư mục cha có ít nhất 128 MiB trống trên phân vùng cần thử. Bài thử kiểm tra các ngưỡng cảnh báo, 7 tiến trình cùng ghi, từ chối mục mới khi đầy, SHA-256 của các mục cũ, mức dung lượng trống tối thiểu và việc ghi tiếp sau khi dọn mục đã xác nhận. Dữ liệu mẫu chỉ dùng tại chỗ và được dọn khi kết thúc.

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

## Layer 0 · Điều tiết tài nguyên

Mặc định mỗi tiến trình RTSP đọc `soc-thermal` và `/proc/meminfo` mỗi 500 ms, kể cả khi chưa có khung hình mới. RAM đã dùng tính theo `100 × (MemTotal − MemAvailable) / MemTotal`. Chu kỳ này độc lập với `system_sample_interval_sec` và `perf_stats_enabled`. Đặt `governor_enabled: 0` để tắt. Cấu hình cũ thiếu các khóa này dùng giá trị mặc định.

- Khi SoC vượt `governor_soc_limit_c` (75 °C) hoặc RAM vượt `governor_ram_limit_pct` (85%), Layer 0 giảm ngay ít nhất 10% ngân sách FPS. EWMA làm mượt từng tín hiệu, CUSUM phát hiện quá tải kéo dài và PID tính mức giảm. Hệ thống áp dụng mức giảm lớn hơn giữa hai kênh.
- Kênh nhiệt giảm tối đa 75%, kênh RAM giảm tối đa 40%. Với cấu hình 20 FPS phân tích và 5 FPS YOLO, hai mức sàn tương ứng là 5/2 FPS và 12/3 FPS. YOLO chỉ chạy nếu đã bật L3. Giới hạn riêng cho RAM giúp tránh giảm quá sâu khi bộ nhớ nền cao do model, bộ đệm hoặc dịch vụ khác.
- Khi EWMA xuống dưới ngưỡng, phần tích phân giảm dần. Khi cả giá trị đo và EWMA thấp hơn ngưỡng ít nhất 3 °C hoặc 3 điểm phần trăm trong 3 giây, mức giảm của kênh đó hạ 5 điểm phần trăm mỗi giây. Nếu mất số đo, kênh đó giữ mức giảm gần nhất.
- Khi RAM vượt ngưỡng, mỗi tiến trình dùng glibc thử trả các trang nhớ trống bằng `malloc_trim(0)` tối đa một lần mỗi 30 giây. Bộ đệm video nén, dữ liệu sự kiện và cache hệ điều hành được giữ nguyên.
- Giới hạn FPS phân tích áp dụng trước bước map/RGA. Cửa sổ xác nhận chuyển động và số khung TAWL thay đổi theo FPS. Tắt `analysis_sampling_enabled` hoặc bật `validation_enabled` hay `l2_capture_enabled` sẽ giữ nguyên chính sách lấy mẫu phân tích đã cấu hình. Tệp phát lại ngoại tuyến giữ nguyên lịch theo PTS.

Trong `logs/<phiên>/cameras/<camera>.log`, dòng `[GOVERNOR]` ghi mức giảm riêng `soc_cut_pct`, `ram_cut_pct` và mức áp dụng `cut_pct` khi khởi động, đổi giới hạn, đổi trạng thái cảm biến hoặc thử thu hồi RAM. `nan` báo thiếu số đo. `run_health.txt` tổng hợp mức giảm lớn nhất, trần FPS thấp nhất và số lần trả RAM theo các đoạn log còn giữ. Dùng `[PERF]` để đối chiếu với FPS thực đo.

Khi đọc kết quả ở FPS thấp, lưu ý hai ảnh hưởng sau.

- L3 cần ít nhất ba lần suy luận không khớp để kết luận `rejected`. Với trần 2 FPS, ba mẫu cần ít nhất một giây chuyển động hợp lệ. Khung phân tích thưa có thể kéo dài khoảng này. Sự kiện ngắn dễ nhận nhãn `insufficient` với lý do `too_few_inferences`. Cả hai nhãn đều không gửi clip sang L4.
- MOG2 và L2 giữ nguyên lịch sử tính theo khung hình. 500 khung tương ứng khoảng 25 giây ở 20 FPS và 100 giây ở 5 FPS, nên nền và vùng chuyển động lặp thích nghi chậm hơn theo thời gian thực.

Chạy `bash tools/check_resource_governor.sh` trên Linux hoặc WSL để kiểm tra với dữ liệu cảm biến mô phỏng.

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
