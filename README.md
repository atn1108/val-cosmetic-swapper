# VAL Cosmetic Asset Swapper (GUI + CLI + Shadow Hook + Minifilter)

Bộ công cụ hoán đổi tài nguyên cosmetic (`.utoc` IoStore) cho Unreal Engine 4/5 trên Windows, gồm giao diện đồ họa `val_swapper_gui.exe`, script dòng lệnh `val_swap.bat`, user-mode hook `shadow_utoc_hook.cpp` và kernel minifilter `driver/shadow_minifilter.c`.

## Thành phần trong Repository

- `val_swapper_gui.exe` / `val_swapper_gui.cpp`: Ứng dụng giao diện Win32 native chọn vũ khí, chọn skin, hỗ trợ Direct Swap và Shadow Mode.
- `val_swap.bat`: Script tương tác (Batch + PowerShell nhúng), hỗ trợ quét `DirectoryIndex` (AES-256-ECB), swap theo tên/ChunkId/JSON, khôi phục `.bak` và cấu hình Registry cho Minifilter.
- `shadow_utoc_hook.cpp`: DLL hook x64 user-mode (`NtCreateFile`, `NtReadFile`, `NtClose`) giữ nguyên file `.utoc` gốc trên đĩa.
- `driver/shadow_minifilter.c` & `driver/shadow_minifilter.inf`: Kernel Minifilter Driver (`FltMgr` / `IRP_MJ_READ`) chuyển hướng đọc vùng `OffsetLengths` và `ChunkMetas` ở tầng kernel.
- `CMakeLists.txt`: Cấu hình biên dịch cho `val_swapper_gui.exe` và `libshadow_utoc_hook.dll`.

---

## 1. Cách dùng `val_swapper_gui.exe` (Giao diện đồ họa)

1. Tải hoặc mở trực tiếp `val_swapper_gui.exe` (nên chạy **Run as Administrator** nếu game nằm trong ổ hệ thống hoặc khi cần ghi Registry cho Minifilter).
2. **Cấu hình thư mục Paks**:
   - Ứng dụng tự động dò từ `C:\ProgramData\Riot Games\Metadata\valorant.live\valorant.live.product_settings.yaml` hoặc các ổ `C:` - `G:`.
   - Nếu chưa tự nhận, bấm **`Browse...`** và trỏ vào thư mục `...\ShooterGame\Content\Paks`.
3. **Quét `.utoc` (tùy chọn khi muốn Auto-Pair theo tên)**:
   - Nhập `AES Key` (64 ký tự hex) vào ô **AES Key (Hex)** rồi bấm **`Scan .utoc`**.
   - Nếu không có AES Key, bỏ qua bước này và dùng ô `Source ID` / `Target ID` (ChunkId dạng hex `0x...`).
4. **Chọn chế độ Apply**:
   - **`Direct .utoc Swap (Auto .bak)`**: Sửa trực tiếp file `.utoc` trong thư mục `Paks` (tự động sao lưu `*.utoc.bak` trước khi ghi).
   - **`Shadow Mode (Zero Disk Tamper)`**: Không sửa file `.utoc` gốc trên đĩa; xuất bản đã swap ra `shadow_paks\<ten_file>.utoc.swapped`, tự sinh `shadow_config.ini` và tự cập nhật Registry `HKLM\SYSTEM\CurrentControlSet\Services\ShadowUtocFilter\Parameters` (nếu chạy bằng quyền Admin).
5. **Chọn vũ khí & skin**:
   - Chọn vũ khí ở cột **`1. Chon Vu Khi`** (`Vandal`, `Phantom`, `Operator`, `Sheriff`, `Ghost`, `Spectre`, `Melee / Knife`).
   - Chọn skin ở cột **`2. Chon Skin`** (hoặc điền tay `Source ID` và `Target ID` ở cột bên phải).
   - Bấm **`Them / Dat Skin >>`** để đưa vào bảng **`3. Danh sach Mod se Apply`**. Có thể lặp lại cho nhiều vũ khí khác nhau.
6. **Áp dụng & Khôi phục**:
   - Bấm **`APPLY MODS`** để thực thi toàn bộ danh sách đã chọn và theo dõi kết quả ở khung log phía dưới.
   - Bấm **`RESTORE ORIGINAL (.bak)`** để khôi phục nguyên bản mọi file `.utoc` từ bản sao lưu `.bak`.

---

## 2. Cách dùng `val_swap.bat` (Menu dòng lệnh)

Bấm đúp chạy `val_swap.bat`:
- `[1]` Quét & tìm Asset / `ChunkId` theo từ khóa (hỗ trợ xuất CSV).
- `[2]` Auto-Swap theo tên thư mục Skin gốc và Skin đích.
- `[3]` Swap thủ công 1 cặp `Source ChunkId <-> Target ChunkId`.
- `[4]` Swap hàng loạt từ file `swap_preset.json` đặt cùng thư mục.
- `[5]` Khôi phục toàn bộ `.utoc` gốc từ `.bak`.
- `[6]` Cài đặt / lưu đường dẫn `Paks` và `AES Key` vào `val_swap_config.json`.
- `[7]` Xuất bản Shadow `.utoc.swapped` + `shadow_config.ini` (không sửa file gốc).
- `[8]` Ghi đường dẫn `\??\...` vào Registry cho Kernel Minifilter `ShadowUtocFilter`.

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

---

## 3. Tự biên dịch từ mã nguồn (CMake)

Yêu cầu CMake >= 3.20 và MSVC hoặc MinGW-w64 (GCC C++20):
```powershell
cmake -B build
cmake --build build --target val_swapper_gui shadow_utoc_hook --config Release
```
Kết quả đầu ra nằm trong `build/val_swapper_gui.exe` và `build/libshadow_utoc_hook.dll`.

---

## 4. Cài đặt Kernel Minifilter Driver (`driver/`)

1. Biên dịch `driver/shadow_minifilter.c` thành `shadow_minifilter.sys` bằng **Windows Driver Kit (WDK 10/11)** hoặc **EWDK** (link với `fltMgr.lib`).
2. Ký driver (chứng chỉ hợp lệ hoặc bật `bcdedit /set testsigning on` trên lab VM).
3. Cài đặt dịch vụ từ `driver/shadow_minifilter.inf` (quyền Administrator):
   ```powershell
   pnputil /add-driver driver\shadow_minifilter.inf /install
   ```
4. Tạo bản shadow `.utoc.swapped` và ghi Registry bằng **`Shadow Mode`** trong `val_swapper_gui.exe` (hoặc mục `[7]` + `[8]` trong `val_swap.bat`).
5. Nạp và gỡ Minifilter:
   ```powershell
   fltmc load ShadowUtocFilter
   fltmc unload ShadowUtocFilter
   ```

---

## 5. Lưu ý kỹ thuật

- Chế độ **Direct Swap** và **User-mode Shadow DLL** (`shadow_utoc_hook.cpp`) dùng cho môi trường nghiên cứu local/offline không bật kiểm tra chữ ký Pak/IoStore và không có kernel anti-cheat.
- Trên môi trường live có `vgk.sys` (Vanguard), việc bật `testsigning`, dùng driver chưa ký, gắn Minifilter lạ (`ShadowUtocFilter`), hoặc làm lệch chữ ký RSA của bảng TOC trong quá trình mount vẫn có thể bị phát hiện hoặc gây lỗi hỏng file game.
