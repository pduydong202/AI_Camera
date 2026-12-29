# Bộ nhận OptiPlex

## Biên nhận L4 và khởi động cùng máy

`GET /health` trả `l4_receipt_version: 1`. Sau khi mất phản hồi PUT video, dùng Bearer token hỏi `GET /v1/events/{device}/{camera}/{session}/{event}.mp4/receipt`. Phản hồi 200 có `upload_bytes` và `upload_sha256` của nội dung đã tải lên trước khi remux. Phản hồi 202 báo đang nhận, 404 với `event_missing` cho phép gửi lại và 409 với `event_corrupt` yêu cầu kiểm tra kho. Ảnh gửi lại cùng metadata và nội dung trả 200. Có thể gửi `X-Captured-Utc` để lưu mốc ghi nhận ở Firefly bên cạnh `received_utc`.

Với kho hiện có trong home và venv FAISS, unit `idal-receiver@.service` dùng tài khoản được chỉ định sau dấu @. Unit đọc token từ `~/.config/ai-camera/receiver-main.token`, dùng Python tại `~/.venvs/idal-receiver-reid/bin/python` và chạy trong `~/AI_Camera/event_receiver` với home dưới `/home/`. Đặt `RECEIVER_HOST`, `RECEIVER_PORT` và `RECEIVER_OUTPUT` trong `~/.config/ai-camera/receiver.env`, giới hạn quyền tệp 0600. Cài unit vào `/etc/systemd/system/`, chạy `sudo systemctl daemon-reload` rồi `sudo systemctl enable --now idal-receiver@$USER.service`. Chỉ dùng một bộ nhận trên cùng kho. Giữ địa chỉ máy chủ ổn định và giám sát dung lượng đĩa.

Chạy trong `event_receiver/` trên Ubuntu, trong LAN tin cậy hoặc VPN. Giữ `server.py`, `fmp4_timing.py` và `reid.py` cùng thư mục.

```bash
sudo apt-get install python3 python3-venv ffmpeg gstreamer1.0-tools \
  gstreamer1.0-plugins-good gstreamer1.0-plugins-bad
read -rsp 'VIDEO_SERVER_TOKEN ' VIDEO_SERVER_TOKEN
export VIDEO_SERVER_TOKEN
python3 server.py --host 0.0.0.0 --port 8080 --output ./received
```

Dùng cùng token với Firefly. HTTP không mã hóa dữ liệu. Giới hạn quyền truy cập cổng 8080.

## Tìm xe tương tự

Dừng bộ nhận cũ trước khi chạy phiên bản có tìm kiếm trên cùng cổng. Giữ biến token trong shell.

```bash
python3 -m venv ~/.venvs/idal-receiver
~/.venvs/idal-receiver/bin/python -m pip install 'faiss-cpu==1.12.0'
~/.venvs/idal-receiver/bin/python server.py --host 0.0.0.0 --output ./received --reid-search
```

- Clip nằm trong `received/<device>/<camera>/<session>/<event>/`. Ảnh và JSON nằm dưới `received/_snapshots/` theo cùng khóa. Hai phần có thể đến khác lúc.
- `POST /v1/reid/search` cần Bearer token và khóa sự kiện. `cross_camera: true` bỏ qua camera nguồn. FAISS so sánh các vector cùng model, lớp và số chiều.
- Chỉ mục dựng khi tìm lần đầu. Khi phát hiện từ 8 ứng viên thiếu ảnh hoặc JSON trong một lần tìm, truy vấn tiếp theo sẽ dựng lại chỉ mục.
- Kiểm tra `[READY]`, `[SNAPSHOT READY]` và `[REJECTED]`. Với lỗi 422, xem lý do remux hoặc timestamp và đối chiếu đúng mã sự kiện.
