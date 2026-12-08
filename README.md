# 🌱 HỆ THỐNG GIÁM SÁT & ĐIỀU KHIỂN VƯỜN THÔNG MINH ĐA TẦNG ỨNG DỤNG ESP32 VÀ TRỢ LÝ AI

![Platform](https://img.shields.io/badge/Platform-ESP32--WROOM--32-blue)
![RTOS](https://img.shields.io/badge/RTOS-FreeRTOS%20Dual--Core-green)
![AI](https://img.shields.io/badge/AI-Google%20Gemini%20Function%20Calling-purple)
![PCB](https://img.shields.io/badge/Hardware-Altium%20Designer%202--Layer%20PCB-orange)

> **Đồ án Tốt nghiệp – Khoa Công nghệ Thông tin, Trường Đại học Kiến trúc Đà Nẵng**  
> **Sinh viên thực hiện:**  
> - **Sinh viên 1:** Hoàng Tư Pháp  *(Phân hệ 1: Phần cứng, Mạch in PCB, Lọc số & Điều khiển thời gian thực Core 1)*  
> - **Sinh viên 2:** Nguyễn Võ Trung Nghĩa  *(Phân hệ 2: Web Dashboard SPA, Telegram Bot & Trợ lý ảo Gemini AI Core 0)*  
> **Giảng viên hướng dẫn:** *Nguyễn Hà Huy Cường *

---

## 📋 1. Giới thiệu tổng quan

Dự án xây dựng mô hình **Vườn thông minh đa tầng (Smart Multi-Tier Garden)** hoạt động tự động hóa vòng kín kết hợp giám sát và điều khiển từ xa qua Internet. Hệ thống khai thác triệt để kiến trúc vi xử lý lõi kép **ESP32-WROOM-32 (240 MHz)** chạy hệ điều hành thời gian thực **FreeRTOS**, phân tách độc lập giữa tác vụ điều khiển phần cứng thời gian thực trên **Core 1** và tác vụ truyền thông mạng – trí tuệ nhân tạo trên **Core 0**.

### ✨ Tính năng nổi bật
* **Giám sát đa thông số thời gian thực:** Nhiệt độ không khí, độ ẩm không khí (DHT22), độ ẩm đất, cường độ ánh sáng (LDR) và đo mực nước bồn chứa không tiếp xúc (siêu âm HC-SR04).
* **Xử lý tín hiệu số tại biên (Edge DSP):** Bộ lọc trung bình trượt tối ưu O(1) (*Moving Average N=5*) cho các kênh ADC 12-bit và bộ lọc **Kalman 1D** ($Q=0.05, R=2.5$) triệt tiêu nhiễu sóng mặt nước khi bơm hoạt động.
* **An toàn điện công nghiệp:** Mạch in **PCB 2 lớp** tự thiết kế trên Altium Designer, cách ly quang hoàn toàn qua **Optocoupler PC817** kết hợp **Transistor C1815**, tách biệt hai nguồn `5V` (điều khiển) và `12V` (4 kênh Relay tải bơm, đèn, quạt) cùng cơ chế khóa bảo vệ chống tràn bồn nước (**Fail-Safe**).
* **Web Dashboard SPA đa trang (`PROGMEM`):** Giao diện quản trị trực quan lưu trữ trực tiếp trong bộ nhớ Flash của ESP32, hoạt động mượt mà trong mạng LAN ngay cả khi mất Internet, hỗ trợ biểu đồ Canvas lịch sử, 4 lịch hẹn giờ đồng bộ **NTP** và xuất báo cáo `.CSV` chuẩn tiếng Việt Excel.
* **Điều khiển từ xa qua Telegram Bot & Google Gemini AI:** Hỗ trợ điều khiển nhanh qua bộ lệnh chuẩn (`/status`, `/auto`, `/manual`, `/bom1_on`...), nhận cảnh báo sự cố khẩn cấp tức thời và trò chuyện bằng tiếng Việt tự nhiên với **Google Gemini AI** (*Context Injection & Function Calling*).

---

## 🏗️ 2. Kiến trúc hệ thống & Phân tách đa lõi ESP32

Hệ thống giao tiếp liên lõi an toàn luồng (*Thread-Safe*) thông qua hai hàng đợi **FreeRTOS Queue** (`tgOutQ` và `tgCmdQ`):

| Nhân xử lý | Phân hệ đảm nhiệm | Nhiệm vụ chính |
| :--- | :--- | :--- |
| **`APP_CPU` (Core 1)** | **Phân hệ 1**Hoàng Tư Pháp ** | • Vòng lặp thời gian thực chu kỳ `400 ms`<br>• Đọc cảm biến & chạy chuỗi lọc số Moving Average O(1) + Kalman 1D<br>• Điều khiển tự động vòng trễ Hysteresis & bảo vệ chống tràn Fail-Safe<br>• Hiển thị thông số trực tiếp lên màn hình LCD 20×4 I2C & lưu cấu hình Flash NVS |
| **`PRO_CPU` (Core 0)** | **Phân hệ 2**Nguyễn Võ Trung Nghĩa ** | • Quản lý kết nối Wi-Fi & đồng bộ giờ NTP (`GMT+7`)<br>• Máy chủ Web nhúng (`Port 80`) phục vụ giao diện Web SPA & RESTful JSON API<br>• Tác vụ bất đồng bộ `tgTask` (`10 KB` Stack) giao tiếp HTTPS Telegram Bot & Google Gemini AI |

---

## 📂 3. Cấu trúc thư mục dự án

```text
Smart-Garden-ESP32/
├── Firmware_ESP32/             # Mã nguồn C++ lập trình cho ESP32-WROOM-32 (Core 0 & Core 1)
│   └── IP23PRM.ino             # Chương trình chính tích hợp Web SPA PROGMEM, Telegram & Gemini AI
├── Hardware_Altium_PCB/        # Hồ sơ thiết kế phần cứng trên Altium Designer
│   ├── Schematic/              # Sơ đồ nguyên lý khối nguồn, ESP32, cảm biến & cách ly quang PC817
│   ├── PCB_2Layer/             # Thiết kế mạch in PCB 2 lớp và mô hình 3D
│   └── BOM/                    # Danh mục linh kiện điện tử (Bill of Materials)
└── README.md                   # Tài liệu giới thiệu và hướng dẫn cài đặt hệ thống