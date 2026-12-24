# Сопоставление концепций старого runtime RA3-Native и x64 runtime SAI2

Языки: [简体中文](x64-runtime-concept-map.zh-cn.md) · [English](x64-runtime-concept-map.en.md) · **Русский** · [日本語](x64-runtime-concept-map.ja.md)

Это **таблица происхождения** имён и ответственности, а не документация API слоя совместимости.

## 1. Область и правила чтения

- **Старая сторона** — унаследованный x86→ARM64 runtime в `runtime/*.cpp` и `runtime/*.h`, а также его `runtime/third_party/`.
- **Новая сторона** — x64-рекомпиляция SAI2 и Win32/WinTab HLE в `runtime/include/` и `runtime/src/`, а также специфичные для SAI2 HLE, адаптеры profile/LPK, политика окон и политика ввода в `apps/sai2/`. Обе части собираются верхним `CMakeLists.txt`.
- Снимок: RA3-Native `origin/main` = `420f4bf`, `feature/x64-base` на момент написания = `fe64cf3`. Тогда `git diff --name-status origin/main..HEAD -- runtime` содержал только добавленные файлы нового runtime и не изменял и не удалял унаследованные `runtime/*.cpp` / `runtime/*.h`.
- Обновление архитектурной миграции (2026-12-24, `9da4c51`): специфичные для SAI2 Win32/WinTab HLE, политика окон, адаптеры profile/LPK и политика ввода перенесены в `apps/sai2/`; runtime вызывает прикладной слой через контракт `runtime/include/application_runtime.hpp`. Дублировавшийся старый `sai2_base_abi.hpp` выведен из использования, а общие проверки Guest-диапазонов перенесены в `recomp_helpers.hpp`. Унаследованная старая сторона остаётся замороженной.
- Типы отношений:
  - **Концептуальный аналог** — близкая ответственность, но типы, разрядность, модель потоков или соглашение вызова могут отличаться.
  - **Разделение/расширение ответственности** — один старый файл или namespace реорганизован в несколько новых модулей.
  - **Только новая сторона** — в старом RA3 runtime аналога нет; не следует придумывать одноимённую унаследованную функцию.

Основные таблицы читаются в обе стороны: слева направо — «куда перешла эта логика RA3 в x64 runtime», справа налево — «какой унаследованной концепции соответствует новый модуль». В разделе 3 приведён быстрый индекс новый→старый.

## 2. Двунаправленные основные таблицы

### 2.1 Модель исполнения, память Guest и модули

| Концепция | Старый runtime RA3-Native | x64 runtime SAI2 | Отношение и границы |
|---|---|---|---|
| Окно адресов Guest и фиксация страниц | `runtime/guest.h`: `namespace guest`, `base`, `init()`, `commit(addr,size)`, `host(addr)` | `runtime/include/guest_vma.hpp`: `recomp::mem::GuestVmaManager`, `virtual_alloc/free/protect/query`, `VmaRegion`, `MemoryBasicInformation64` | **Концептуальный аналог/расширение**. Старая сторона напрямую фиксирует 32-битное окно Guest около 4 GiB; новая управляет reserve/commit/protect/query для 64-битного VA с ограничением младших 39 бит. |
| Доступ к памяти Guest | `runtime/guest.h`: `guest::load<T>(uint32_t)`, `guest::store<T>(uint32_t,T)`; `G8/G16/G32/S8/S16/S32` в `runtime/cpu.h` | `runtime/include/recomp_helpers.hpp`: `recomp::mem_r<T>(uint64_t)`, `mem_w<T>`, `mem_r_probed/mem_w_probed` | **Концептуальный аналог**. Адресация расширена с 32 до 64 бит и получила пробные пути обработки сбоев; не переименовывайте старые макросы/функции целиком в новые шаблоны. |
| Состояние рекомпилированной функции | `runtime/cpu.h`: `struct CPU`, `struct X128`, `using LiftedFn = void (*)(CPU*)` | `runtime/include/recomp_helpers.hpp`: `struct CPUContext`, `using RecompFn = void (*)(CPUContext*)` | **Прямой концептуальный преемник, но не совместимость по layout**. Старое состояние содержит 32-битные GPR и x87/MMX/XMM; новое явно содержит Win64 GPR/RIP/RFLAGS/XMM и смежное состояние. Разные имена намеренны. |
| Контекст раскрутки Windows | В `runtime/cpu.h` есть только `GuestLongjmp`, без семантики unwinding | `runtime/include/guest_unwind.hpp`: `Context64`, `ExceptionRecord64`, `RuntimeFunction`, `rtl_virtual_unwind`, `hle_RtlUnwindEx`; `runtime/src/os/guest_seh.cpp` | **В основном только новая сторона**. Старый `longjmp` — локальное соглашение игры RA3; новый runtime реализует Win64 x64 SEH, аппаратные исключения и контексты MSVC C++ EH. `Context64` не является псевдонимом `CPUContext`. |
| Косвенный вызов/переход | `runtime/cpu.h`: `call_target(CPU*,uint32_t)`, `call_target_ic`, `LiftedEntry lifted_table[]`, `ICALL` | `runtime/include/recomp_helpers.hpp`: `recomp::dispatch_indirect(CPUContext*,uint64_t)`; `ModuleManager::resolve_code_va/try_dispatch_hle` | **Аналог/расширение**. Старый поиск идёт по статической таблице lifted RA3 и import stub; новый также охватывает рекомпилированные PE, встроенные HLE-модули и экспорты. |
| Повторный вход в Guest из хоста | Сгенерированный runner вызывает lifted-функции через `LiftedFn(CPU*)` | `runtime/src/core/abi_thunks.cpp`: `call_guest_from_host`, `current_guest_tid`; пути обратных вызовов в `runtime/src/os/guest_thread.cpp` | **Концептуальный аналог**. Новая сторона явно передаёт аргументы/результаты Win64 и проверяет, разрешено ли текущему потоку исполнять Guest-код. |
| Представление и загрузка образа PE | `runtime/pe_loader.h/.cpp`: `pe::Image`, `pe::Section`, `pe::load(path,img,err)`; `runtime/launch.h`: `rt::launch` | `runtime/include/module_manager.hpp`: `RecompModuleDesc`, `LoadedModule`, `ModKind`, `ModuleManager`; `runtime/include/pe_runner.hpp`: `run_recompiled_pe_exe` | **Расширение ответственности**. Старая загрузка готовит образ для единственного runner RA3; новая управляет встроенными HLE, рекомпилированными PE и data-only модулями, а также экспортами, ресурсами и релокациями. |
| Точка входа/исполнитель | `runtime/runner.cpp`, `loadtest.cpp`, `launch.cpp` и внешне сгенерированные `lifted_*.cpp` из `LIFTED_DIR`, образующие `ra3run` | `runtime/src/core/main_cli.cpp`, `recomp_exe_main.cpp`, `pe_runner.cpp` | **Аналогичная роль**. Старое ядро — одноцелевой runner RA3; новое обслуживает автономный CLI, многомодульные рекомпилированные PE и Android-хост. |
| Общий хост-аллокатор кучи | `runtime/heap.cpp`: `gmalloc`, `gfree`, `grealloc`, `gsize`, `heapInit` | `runtime/include/guest_heap.hpp`: `recomp::mem::init_guest_heap`, `hle_malloc/calloc/realloc/free` | **Легко спутать; прямой связи нет**. Старые `g*` управляют кучей Guest RA3; новые `hle_*` — механизм хост-выделения для HLE/объектов нового runtime. Общее слово «heap» не повод давать одинаковые имена. |

### 2.2 Win32 HLE, потоки и состояние ошибок

| Концепция | Старый runtime RA3-Native | x64 runtime SAI2 | Отношение и границы |
|---|---|---|---|
| Регистрация и диспетчеризация импортов Win32 | `runtime/imports.h/.cpp`: `namespace imports`, `HostFn=void(*)(CPU*)`, `Entry`, `registerFn`, `registerData`, `bind`, `addDynamic`, `lookup` | `runtime/include/module_manager.hpp`: `register_hle_module`, `register_hle_export`, `lookup_hle_stub_va`, `try_dispatch_hle`, `get_proc_address`; таблицы `reg(...)` и `k32_*`/`u32_*` в `apps/sai2/sai2_win32_iat_hle.cpp` | **Расширение ответственности**. Старая сторона ориентирована на привязку IAT/динамических stub RA3; новая также сохраняет статические Win32 IAT и разрешает форвардеры DLL/модули. x64-thunk больше не использует сигнатуру `CPU*`. |
| Kernel32/OS API HLE | `runtime/kernel32.cpp`, `runtime/misc.cpp` (плюс `dsound.cpp`, `ws2.cpp` по необходимости) | `runtime/include/ntdll_kernel_hle.hpp`, `runtime/src/os/ntdll_kernel_hle.cpp`, `apps/sai2/sai2_win32_iat_hle.cpp` | **Разделение ответственности**. Старая сторона — нужное RA3 подмножество и игровые частные случаи; новая отделяет общие ntdll/объекты ядра, файлы, реестр и синхронизацию от SAI2-специфичного слоя импортов. Сопоставляйте API по регистрациям, а не по именам файлов. |
| TEB, LastError, идентификатор потока | `runtime/cpu.h`: `CPU::fsbase`; `lastErrorAddr()`, `setLastError`, `getLastError` в `runtime/kernel32.cpp` читают/пишут общий TEB игры; `imports.cpp`: `thread_local Entry* current` | `CPUContext::gs_base`; `t_current_ctx`, `current_guest_tid` (`abi_thunks.cpp`/`guest_thread.cpp`); `t_last_error`, `hle_GetLastError/setLastError` в `ntdll_kernel_hle.cpp` | **Та же роль, другой механизм**. x86 FS/TEB заменён смещениями x64 GS/TEB; LastError синхронизирует локальное для потока состояние с TEB Guest. Не опирайтесь на старое имя поля `CPU::fsbase`. |
| Потоки Guest и callback завершения | Старый runtime размещает игровые потоки напрямую, детали разбросаны по `kernel32.cpp`; отдельной абстракции в стиле x64 нет | `runtime/src/os/guest_thread.cpp`: `call_guest_from_host`, `current_guest_tid`, `FlsManager::run_thread_exit_callbacks`; `runtime/include/guest_fls.hpp`, `guest_sync.hpp` | **Реорганизация/расширение новой стороны**. Старые аналоги — TEB и thread API kernel32; новая сторона явно различает хост-потоки и Guest TID и реализует семантику FLS. |
| Критические секции/SRW-блокировки | Старое поведение встроено/специфично для игры в `runtime/kernel32.cpp`, отдельных имён типов нет | `runtime/include/guest_sync.hpp`: `RtlCriticalSection64`, `SrwLock64`, `hle_enter/leave_critical_section`, `hle_acquire/release_srw_lock_*`; реализация в `guest_thread.cpp` | **Концептуальный аналог/семантика WOW новой стороны**. Разные имена уместны; не заменяйте новую реализацию futex/SRW упрощённой старой критической секцией. |
| Исключения и диагностика сбоев | Отдельной подсистемы SEH нет; только `GuestLongjmp` в `runtime/cpu.h`; диагностика в основном через `rt::log`/trace | `runtime/src/os/guest_seh.cpp`, `crash_reporter.cpp`, `runtime/include/crash_reporter.hpp`; тесты инъекции в `tests/eh_tests.cpp` | **Только новая сторона**. Новый runtime обрабатывает Win64 unwind, C++ EH, аппаратные сбои и двухстековые отчёты; `GuestLongjmp` не является заменяющим интерфейсом. |

### 2.3 Ввод, окна, GDI и графика

| Концепция | Старый runtime RA3-Native | x64 runtime SAI2 | Отношение и границы |
|---|---|---|---|
| Ввод Android → ввод Guest | `runtime/input.h/.cpp`: `namespace input`, `onTouch`, `onMouse`, `onKey`, `onChar`, `setViewProj`, `dragTick`, `keyEvent`, состояние жестов HUD/миникарты RA3 | `runtime/src/input/agdk_stylus_bridge.cpp`, `runtime/include/wintab_hle.hpp`; `guest_pointer_dispatch.cpp`/`.hpp`; `pointer_hle.hpp`, `canvas_gesture.hpp` (общий автомат жестов и контракт `CanvasGesturePolicy`) | **Сходная роль, другая реализация**. Старая сторона превращает ввод Android непосредственно в игровые действия RA3 и несколько сообщений Win32; новая нормализует pen/finger/mouse и затем маршрутизирует WinTab, Windows Ink `WM_POINTER`, устаревший mouse и жесты холста (политика распознавания холста и жестов SAI2 вынесена в `apps/sai2/sai2_canvas_gesture.cpp`). Старый `onTouch` не заменяет точку входа нового HLE. |
| IME/текстовый ввод | `onChar` и небольшие симуляции сообщений в старом `runtime/input.cpp`; полного моста IMM32 нет | `runtime/include/ime_bridge.hpp`, `runtime/src/input/ime_bridge.cpp` | **Только новая сторона/расширение**. Не считайте старый `onChar` API IME. |
| Дерево окон, очереди сообщений, состояние кнопок/клавиш | Старые `runtime/misc.cpp` и `input.cpp` симулируют только нужные RA3 дескрипторы/сообщения; `GetMessageA/PeekMessageA` обслуживают игровой цикл напрямую | `runtime/include/user32_queue.hpp`, `runtime/src/gui/user32_wm.cpp`: `WindowManager`, `WinMsg64`, `ThreadMessageQueue`, `VisibleWindowSnap`, `def_window_proc_w`; capture/focus/atomic-состояние координируется с `guest_thread.cpp` и `ime_bridge.cpp` | **Замена/расширение ответственности**. Полного аналога WindowManager в старой стороне нет; новая сторона — настоящая модель окон Win32, от которой зависят SAI2/SFL. |
| GDI/шрифты/растеризация вне экрана | Отдельного GDI/FreeType/HarfBuzz HLE нет; в основном пути `gfx`/Direct3D | `runtime/include/gdi_cpu.hpp`, `runtime/src/gui/gdi_skia.cpp`, `font_registry.hpp`, `font_harfbuzz.cpp`, `runtime/src/dialog/com_file_dialog.cpp` и др. | **Только новая сторона**. `third_party/freetype` и `third_party/harfbuzz` обеспечивают общее измерение глифов и сглаженные растровые маски; верхний `third_party/skia` — необязательная зависимость CPU-растеризации. Унаследованный `runtime/third_party/etcpak/vma` им не служит. |
| Финальное представление/композиция | `runtime/gfx.h`: `namespace gfx`, `setWindow`, `acquire/release`, `beginFrame/swap`, `drawOverlayAndPresent`; `runtime/gfx_gles.cpp` | `runtime/include/hybrid_compositor.hpp`, `runtime/src/gfx/hybrid_compositor.cpp`; вызовы present/JNI в `runtime/src/core/android_jni_bridge.cpp` | **Аналогичная роль**. Старая сторона владеет egl/vulkan-окном RA3 и представлением кадров; новая — смешанными поверхностями GDI+3D, Surface Android и координацией потоков ввода/рендера. Интерфейсы и контракты потоков различны. |
| Трансляция Direct3D/GPU API | `runtime/d3d9.h`, `runtime/d3d9*.cpp`, `d3d9_fx*`, `d3d9_sh*`, `d3d9_ui*`: слой объектов D3D9 RA3, например `d3d::Obj`, `d3d::makeSurface` | `runtime/include/d3d11_dxvk_proxy.hpp`, `runtime/src/gfx/d3d11_dxvk_proxy.cpp`, `wgl_angle_proxy.hpp`, `src/gfx/wgl_angle_proxy.cpp` | **Частичное совпадение ролей, не порт**. Старая сторона нацелена на D3D9/D3DX9 RA3; новые прокси — D3D11/DXGI→DXVK/Vulkan и WGL→ANGLE/GLES для необязательных GPU-путей SAI2. Не переносите старые символы `d3d::` под имена новых прокси. |
| Файлы/диалоги/SAF | Перечисление/чтение/запись файлов в основном через `kernel32.cpp`; модели аренды SAF нет | `runtime/src/dialog/com_file_dialog.cpp`, `saf_lease_table.cpp`, `include/saf_lease_table.hpp`, а также GuestHandleTable/файловые отображения в `ntdll_kernel_hle.cpp` | **Частичное пересечение, в целом расширение**. Базовые роли файловых дескрипторов похожи; SAF/COM-диалоги — специфичные для Android-хоста концепции. |

### 2.4 Граница прикладного слоя SAI2 и runtime

| Концепция | Старый runtime RA3-Native | x64 runtime SAI2 | Отношение и границы |
|---|---|---|---|
| Адаптация приложения и граница платформенных сервисов | Отдельного прикладного слоя нет; логика, специфичная для RA3, находится прямо в старом runtime | `runtime/include/application_runtime.hpp` задаёт общий контракт; `apps/sai2/application_runtime.cpp` реализует регистрацию/телеметрию Win32 HLE, настройку profile/LPK, политику ввода и подключение политики жестов холста | **Только новая сторона**. Общие вызывающие стороны зависят только от контракта; приватные пути SAI2 не должны возвращаться в `runtime/`. |
| Специфичные для SAI2 HLE, политика окон/жестов и PE profile | Старой стороне не соответствует слой SAI2/SFL | `apps/sai2/sai2_win32_iat_hle.{cpp,hpp}`, `sai2_owned_window_policy.hpp`, `sai2_canvas_gesture.cpp`, `overrides.cpp`, `application_runtime.cpp`, `profiles/*.json` | **Прикладной слой цели**. Регистрация Win32 IAT, политика окон SAI2/SFL и политика жестов холста находятся вместе с приложением; JSON-описания привязаны к отпечатку PE и проверяются при загрузке. |
| Общий словарь Win32 HRESULT | Модули старой стороны используют литералы `0x8007xxxx` или локальные константы файла | `runtime/include/win32_status.hpp`: signed `recomp::win32::HRESULT`, константы `E_*`/`S_*`, `hresult_from_win32()`, `hresult_to_guest_rax()` | **Общий словарь runtime**. Активные HLE используют общие типы; специфичные коды D3D/DSound, битовые флаги и малые коды LastError остаются отдельно. |
| Общий словарь стилей окон Win32 | Старая сторона записывает стили окон литералами или локальными значениями | `runtime/include/win32_window_styles.hpp`: unsigned typed константы `kWs*` / `kWsEx*` и комбинационные маски | **Общие ABI-константы**. Используются WindowManager, SAI2 HLE и тестами; различают `WS_EX_NOPARENTNOTIFY=0x4` и `WS_EX_DLGMODALFRAME=0x1`. Приватные style-биты SFL и флаги меню/прочие остаются отдельно. |

### 2.5 Граница сторонних зависимостей

| Расположение зависимости | Аналог старого runtime | Аналог нового runtime | Вывод |
|---|---|---|---|
| `runtime/third_party/etcpak` | Зависимость x86 runtime RA3 для DXT→ETC2 | Новых x64-точек вызова нет; остаётся в унаследованном runtime | Хранить без изменений, чтобы совпадать с деревом RA3-Native. |
| `runtime/third_party/vma` | Зависимость старой gfx/Vulkan | Соответствующей зависимости SAI2 x64 нет | Не перемещать и не удалять только потому, что это зависимость runtime. |
| Верхние `third_party/freetype`, `harfbuzz`, `mimalloc`, `skia`, `gfx` | Аналога в старом runtime нет | Зависимости верхнего CMake SAI2 x64 (формирование глифов, куча с младшими 39 битами, GDI/CPU-растеризация, GPU-прокси); FreeType/HarfBuzz закреплены на release-тегах | Только новая сторона; оставить наверху и вне унаследованного `runtime/third_party`. |

## 3. Быстрый индекс новый→унаследованный

| Новый файл/модуль SAI2 x64 | Унаследованный аналог/ориентир RA3 | Примечания |
|---|---|---|
| `runtime/include/recomp_helpers.hpp`, `src/core/abi_thunks.cpp` | `runtime/cpu.h`, lifted-вызовы старого runner | Машинное состояние — `CPUContext`; структурной замены старому `ICALL` нет. |
| `runtime/include/guest_vma.hpp` | `runtime/guest.h/.cpp`, `namespace guest` | Прямой концептуальный преемник управления памятью. |
| `runtime/include/guest_heap.hpp`, `src/mem/guest_heap.cpp` | Лишь смежная роль с `runtime/heap.cpp` | **Не** прямой преемник `gmalloc`; не выравнивайте имена искусственно. |
| `runtime/include/module_manager.hpp`, `src/core/module_manager.cpp` | Совокупные роли `pe_loader.*`, `imports.*`, `launch.*` | Единая загрузка, экспорты и встроенные HLE-модули. |
| `runtime/include/pe_runner.hpp`, `src/core/pe_runner.cpp` | `runtime/pe_loader.*`, `runner.cpp`/`loadtest.cpp` | Исполнитель рекомпилированной точки входа. |
| `runtime/include/user32_queue.hpp`, `src/gui/user32_wm.cpp` | Фрагменты симуляции оконных сообщений в `misc.cpp`/`input.cpp` | Полного старого аналога нет; это настоящий HLE окон/очередей/AWM. |
| `runtime/include/gdi_cpu.hpp`, `src/gui/gdi_skia.cpp`, `font_registry.hpp`, `font_harfbuzz.cpp` | Отдельного GDI/шрифтового HLE нет; только роль представления в `runtime/gfx*` | Только новая сторона; не придумывайте старые псевдонимы символов. |
| `runtime/include/ntdll_kernel_hle.hpp`, `src/os/ntdll_kernel_hle.cpp` | OS-прослойки `kernel32.cpp`, `misc.cpp`, `ws2.cpp` и др. | Реорганизованный общий слой Win32/ntdll-объектов и HLE. |
| `apps/sai2/sai2_win32_iat_hle.cpp` | Идея привязки/диспетчеризации из `imports.cpp`; конкретным API RA3-аналога нет | Специфично для SAI2; префиксы `k32_*`/`u32_*` намеренны. |
| `runtime/include/application_runtime.hpp`, `apps/sai2/application_runtime.cpp`, `apps/sai2/sai2_canvas_gesture.cpp`, `apps/sai2/overrides.cpp`, `apps/sai2/profiles/*.json` | В старой стороне нет отдельного прикладного слоя или PE-привязанного profile | HLE, политика окон, политика жестов холста, profile/LPK и политика ввода SAI2 подключаются через общую границу; общий runtime не включает прикладные заголовки SAI2. |
| `runtime/include/win32_status.hpp` | Локальные константы модулей или прямые литералы старой стороны | Общий signed HRESULT; состояния Win32 facility выводятся через `hresult_from_win32`, а guest RAX использует helper с расширением нулями. |
| `runtime/include/win32_window_styles.hpp` | Старая сторона записывает стили окон локальными значениями или литералами | Общие typed constexpr для `WS_*` и `WS_EX_*`; используются WindowManager, SAI2 HLE и тестами GUI/WinTab, приватные биты SFL остаются в app. |
| `runtime/src/os/guest_thread.cpp`, `include/guest_sync.hpp`, `guest_fls.hpp` | Потоки/LS/синхронизация в `kernel32.cpp`, `thread_local current` в `imports.cpp` | Явные расширения Win64; пофункционального одноимённого старого эквивалента нет. |
| `runtime/src/os/guest_seh.cpp`, `include/guest_unwind.hpp`, `crash_reporter.cpp` | `GuestLongjmp` в `runtime/cpu.h` — лишь отдалённый ориентир | Win64 EH/SEH и диагностика — средства новой стороны. |
| `runtime/src/input/agdk_stylus_bridge.cpp`, `pointer_hle.hpp`, `wintab_hle.hpp`, `guest_pointer_dispatch.cpp`, `ime_bridge.cpp`, `canvas_gesture.hpp` | Роль моста Android→ввод в `runtime/input.h/.cpp` | Модели устройств, указателей и жестов разделены; в `canvas_gesture.hpp` остаётся только общий автомат, а политику жестов предоставляет app-слой; старый `onTouch` не новый API. |
| `runtime/src/gfx/hybrid_compositor.cpp`, `d3d11_dxvk_proxy.cpp`, `wgl_angle_proxy.cpp` | Роли представления/GPU в `gfx.h`, `gfx_gles.cpp`, `d3d9*.cpp` | Целевые графические API отличаются; общая только роль «перевести и показать». |
| `runtime/src/dialog/com_file_dialog.cpp`, `saf_lease_table.cpp`, `lpk_patcher.cpp`, `android_jni_bridge.cpp` | Аналога в старом runtime нет | Специфично для SAI2/Android-хоста. |
| x64-регрессии в `tests/*` (EH, GUI, WinTab, SAF, D3D11/GL, ограничения, хеш производительности) | Идеи дифференциального/рантайм-тестирования в старых `tests/` RA3 | Имена и уровни следуют новым рискам, а не одноимённому портированию. |

## 4. Соглашения об именовании

1. **Заморозить унаследованную сторону**: не переписывайте имена `guest::`, `pe::`, `imports::`, `input::`, `gfx::`, `d3d::` в `runtime/*.h` и не переносите старые файлы в `runtime/src/`. Это сохраняет прямой diff, blame и проверку сборки относительно upstream RA3-Native.
2. **Новые типы и namespace на новой стороне**: имена в `recomp::`, `recomp::mem::`, `recomp::os::`, `recomp::eh::`, `recomp::gui::`, `recomp::input::`, `recomp::gfx::` выражают новые контракты. Не переименовывайте `CPUContext`, `Context64`, `GuestVmaManager`, `RecompFn` или `hle_malloc` в старые короткие имена только ради сходства.
3. **ABI-имена должны быть точными**: экспорты Win32/WinTab/PE — `CreateFileW`, `GetMessageW`, `WM_POINTER*`, `GetPointerPenInfo`, `Wtk*` — следуют внешним спецификациям независимо от внутреннего стиля.
4. **Сопоставляйте концепции через эту таблицу**: если новый модуль наследует старую концепцию, добавьте строку и отметьте прямое соответствие, разделение или только сходство ролей. При копировании старого алгоритма вместо переписывания укажите старый путь/функцию и причину в комментарии к исходнику.
5. **Не поддерживайте две одноимённые реализации**: общий код выделяйте только для действительно общей реализации; иначе сохраняйте разные имена и это сопоставление, чтобы не смешивать старые x86 `CPU*`/`uint32_t` адреса Guest с x64 `CPUContext*`/`uint64_t` VA.

## 5. Сопровождение

При добавлении, разделении или переименовании модулей x64 runtime обновляйте основные таблицы и обратный индекс; если меняются только детали реализации, концептуальное соответствие сохраняется. Проверка унаследованной границы:

```powershell
git diff --name-status origin/main..HEAD -- runtime
```

Унаследованные `runtime/*.cpp`, `runtime/*.h`, `runtime/third_party/` не должны показывать изменения или удаления. Если upstream-старый runtime действительно требует исправления, оформите его отдельным коммитом и обновите затронутые строки здесь.
