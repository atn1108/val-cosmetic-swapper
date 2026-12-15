# VAL Cosmetic Asset Swapper (Local IoStore & Shadow Hook)

Bộ công cụ hoán đổi tài nguyên cosmetic (`.utoc` IoStore) cho Unreal Engine 4/5 trên Windows, gồm script tương tác `val_swap.bat` (không cần cài Python) và module C++20 `shadow_utoc_hook.cpp` hỗ trợ chuyển hướng đọc trên RAM mà không sửa file gốc trên ổ cứng.

## Thành phần

- `val_swap.bat`: Công cụ dòng lệnh/menu chính (Batch + PowerShell nhúng), hỗ trợ giải mã `DirectoryIndex` (AES-256-ECB), tìm kiếm `ChunkId`, tự ghép cặp skin, swap hàng loạt theo JSON, sao lưu/khôi phục `.utoc.bak` và xuất shadow `.utoc`.
- `shadow_utoc_hook.cpp`: DLL hook x64 (`NtCreateFile`, `NtReadFile`, `NtClose`) giữ nguyên file `.utoc` gốc trên đĩa và chỉ ghi đè vùng `ChunkOffsetLengths` / `ChunkMetas` trên buffer bộ nhớ sau khi vượt qua pha mở file kiểm tra ban đầu.
- `CMakeLists.txt`: Cấu hình build cho `shadow_utoc_hook`.

## Yêu cầu

- Windows 10 / 11 (x64), PowerShell tích hợp sẵn.
- Nếu tự biên dịch `libshadow_utoc_hook.dll`: CMake >= 3.20 và MSVC hoặc MinGW-w64 (GCC C++20).

## Hướng dẫn sử dụng `val_swap.bat`

### Bước 1: Khởi chạy và kiểm tra đường dẫn game
1. Bấm đúp chạy `val_swap.bat` (nên chọn **Run as Administrator** nếu game cài trong ổ hệ thống).
2. Công cụ tự đọc `C:\ProgramData\Riot Games\Metadata\valorant.live\valorant.live.product_settings.yaml` hoặc quét các ổ `C:` - `G:` để điền sẵn `Paks Dir`.
3. Nếu dòng `Paks Dir` hiện `[CHUA CAU HINH]` hoặc sai thư mục, chọn `[6]` để nhập lại đường dẫn tới `ShooterGame\Content\Paks` và nhập `AES Key` (64 ký tự hex) nếu cần tìm asset theo tên. Cấu hình được lưu vào `val_swap_config.json`.

### Bước 2: Tìm `ChunkId` của Skin
- Chọn `[1]` -> chọn file `.utoc` cần đọc -> nhập từ khóa (ví dụ `Vandal`, `Prime`, `Reaver`, `Knife`).
- Kết quả hiển thị dạng `[Type] ChunkId -> Path`. Có thể chọn `y` để xuất toàn bộ ra `asset_search_result.csv`.

### Bước 3: Thực hiện Swap
Có 3 cách:

1. **Auto-Swap theo tên (`[2]`)**: Nhập từ khóa thư mục skin gốc (ví dụ `Guns/Rifles/AK/Default`) và skin đích (ví dụ `Guns/Rifles/AK/Prime`). Script tự đối chiếu tên file/hậu tố (`Mesh`, `MI`, `Diffuse`, `Normal`, `Anim`...) để ghép cặp và swap.
2. **Swap thủ công (`[3]`)**: Nhập trực tiếp `Source ChunkId` và `Target ChunkId` (dạng hex `0x...`).
3. **Swap hàng loạt bằng JSON (`[4]`)**: Tạo file `swap_preset.json` cùng thư mục với `val_swap.bat` theo mẫu dưới rồi chọn `[4]`.

Mẫu `swap_preset.json`:
```json
{
  "utoc": "pakchunk0-WindowsClient.utoc",
  "pairs": [
    {
      "name": "SkeletalMesh",
      "source": "0x1A2B3C4D5E6F0001",
      "target": "0x9F8E7D6C5B4A0001",
      "type": 1
    },
    {
      "name": "MaterialInstance",
      "source": "0x1A2B3C4D5E6F0002",
      "target": "0x9F8E7D6C5B4A0002",
      "type": 1
    }
  ]
}
```

### Bước 4: Khôi phục file gốc
- Mỗi lần swap trực tiếp (`[2]`, `[3]`, `[4]`), tool tự sao lưu file gốc thành `*.utoc.bak`.
- Chọn `[5]` để khôi phục toàn bộ file `.utoc` về nguyên trạng ban đầu.

## Hướng dẫn chế độ Zero-Disk-Tamper (`[7]` + Shadow DLL)

Chế độ này giữ nguyên 100% file `.utoc` gốc trong thư mục game (không đổi hash trên đĩa):

1. Biên dịch `shadow_utoc_hook`:
   ```powershell
   cmake -B build
   cmake --build build --target shadow_utoc_hook --config Release
   ```
2. Chạy `val_swap.bat`, chọn `[7]` và trỏ tới `swap_preset.json`.
   - File đã swap được tạo tại `shadow_paks\<ten_file>.utoc.swapped`.
   - File `shadow_config.ini` được tự động sinh cùng thư mục.
3. Đặt `libshadow_utoc_hook.dll` (hoặc `shadow_utoc_hook.dll`) và `shadow_config.ini` cùng thư mục, sau đó nạp DLL vào tiến trình mục tiêu.

## Lưu ý kỹ thuật

- Các chế độ sửa `.utoc` trực tiếp (`[2]`, `[3]`, `[4]`) phù hợp cho môi trường nghiên cứu offline không bật kiểm tra chữ ký Pak/IoStore.
- `shadow_utoc_hook.cpp` chạy ở user-mode (`ntdll.dll` inline hook), giải quyết việc giữ nguyên hash file trên ổ cứng. Trên môi trường live có kernel driver `vgk.sys` (Vanguard) bảo vệ `OpenProcess` và kiểm tra toàn vẹn `ntdll.dll` trong bộ nhớ, user-mode hook sẽ bị driver kernel chặn.
