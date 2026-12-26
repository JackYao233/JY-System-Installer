# JY System Installer

从现有 Windows 里直接安装 Windows：选 ISO、演练检查、确认后安装。可以保留原系统、把新系统装到另一个分区，也可以清空当前系统重装，或者装到移动硬盘。面向基于 Windows 原版 ISO 修改 `install.wim` 的定制系统，也支持微软原版 ISO。

> [!WARNING]
> **开发中，不要在实体机上执行安装。** 安装会格式化所选分区并修改启动配置。目前只在隔离的 VMware 虚拟机里验证过。默认构建仅支持演练。启用写入的版本能清空硬盘，请仅在隔离虚拟机中使用可丢弃的虚拟磁盘测试，禁止物理磁盘直通。详见[虚拟机测试说明](native/vm-test/README.md)。

## 功能

- **直接选 ISO**：只读挂载，读取系统版本，把 `install.wim`、`install.esd` 或分卷 `install.swm` 暂存到非目标分区后校验并安装。也可以直接选这几种文件，分卷选第一个，其余的放在同一个文件夹。
- **放进 ISO 里用**：单个 `setup.exe` 替换 ISO 根目录原来的安装程序，在 Windows 里打开就直接用这张盘里的镜像。也能加进 `boot.wim`，从光盘启动后在 PE 里安装，电脑上可以没有 Windows。制作脚本是 [make-iso.ps1](native/setup/make-iso.ps1)。
- **32 位和 64 位**：支持 32 位 Windows，以及 `x64`、`x86` 合在一张盘里的 ISO。只列出这台电脑能启动的版本。
- **覆盖当前系统**：用 ISO 自带的 `boot.wim` 制作安装环境，重启后在里面清空并安装。清空前可以取消；安装中途断电，重新开机会继续。只有一个 C 盘也可以，不改分区表。
- **从 C 盘分出空间**：只有一个 C 盘、没有空分区时，填一个大小，安装器会缩小 C 盘并新建分区来装第二个系统，C 盘里的系统和文件都保留。这一步会改动分区表：先备份重要文件，关闭其他程序，期间不要断电。C 盘有 BitLocker 时必须先解密。
- **安装到移动硬盘**（Windows To Go）：清空选中的 USB 硬盘并自动分区，装好后插到别的 64 位 UEFI 电脑也能启动。只列出 USB 硬盘，安装时不改动电脑自己的硬盘和启动菜单。启动后默认能看到电脑自己的硬盘，可以关掉。
- **先演练再执行**：演练会检查固件、分区类型、容量和镜像 SHA-256，不写目标分区。通过后给出确认码，执行的就是演练通过的那一份任务。
- **按分区身份识别**：使用磁盘和分区的 GUID（MBR 用磁盘签名）加偏移、长度定位分区，不依赖盘符或磁盘序号。格式化前再次核对，有变化就停止。
- **BitLocker 检查**：原系统的保护没有暂停，或目标分区锁定时，停止并说明怎么处理。目标分区已加密但已解锁时，提示两次后直接清空，不用先解密。
- **启动菜单**：保留原系统为默认项，名称默认取自镜像（原版显示为「Windows 11」，定制系统用自己的名字），可以修改，默认使用传统文字菜单。
- **可选**：向新系统写入跳过 Windows 11 硬件检查的设置；把当前系统的第三方驱动装进新系统（位数必须相同）。

## 验证状态

| 场景 | 状态 |
| --- | --- |
| x64 UEFI 双系统，Windows 11 25H2 原版 | 虚拟机通过 |
| x64 UEFI 双系统，定制镜像（ZFY OS Alpha），从 ISO 安装 | 虚拟机通过 |
| 跳过 Windows 11 硬件检查 | 无 TPM 的虚拟机通过：新系统能用，升级程序的硬件检查也放行；完整的原地升级未验证 |
| x64 UEFI 覆盖当前系统，25H2 原版和定制镜像 | 虚拟机通过 |
| Legacy BIOS / MBR，双系统和覆盖，包括启动文件就在 C 盘的老式分区 | 虚拟机通过 |
| 32 位 Windows（UEFI 和 BIOS），双系统和覆盖 | 虚拟机通过 |
| ESD 镜像，原版 Windows 10 和定制镜像（Honkai OS 1.6 x86） | 虚拟机通过 |
| BitLocker 检查 | 虚拟机通过，含 TPM：暂停保护后另装系统，原系统不要恢复密钥 |
| 把当前系统的驱动装进新系统 | 虚拟机通过：双系统和覆盖；实体机和 32 位未测 |
| 分卷镜像 `install.swm` | 虚拟机通过：ZFY 拆成 3 个分卷，双系统和覆盖，含中途断电和只有一个 C 盘；32 位程序只用小镜像测过 |
| 光盘根目录的 `setup.exe`，在 Windows 里打开 | 虚拟机通过：双系统和覆盖，自动用这张盘里的镜像 |
| 从光盘启动，在 JYPE 里安装 | 虚拟机通过：UEFI（开着安全启动）的空硬盘、清空现有系统、双系统，传统 BIOS 的空硬盘。UEFI 空硬盘也从虚拟 USB 硬盘启动装过，没有用真正的 U 盘测过 |
| 从 C 盘分出空间装第二个系统 | 虚拟机通过：UEFI 和传统 BIOS，含中途断电和重试，C 盘有 BitLocker 时拒绝、解密后安装；32 位只有模拟自测 |
| 安装到移动硬盘 | 虚拟机通过：25H2 和 ZFY，换电脑启动也通过。真正的 USB 硬盘没有测过 |
| 实体机 | 未测试 |

**已知问题**：新系统装在另一块硬盘上时，如果固件开启了快速启动（Fast Boot），可能报 `0xc000000e`。关闭固件的快速启动即可。这个结论来自 VMware，实体机未验证。

## 构建

需要 Windows 10/11 x64、CMake 3.20 以上和支持 C++17 的 MinGW-w64。目前只用 CLion 自带的 MinGW（GCC 15）和 Ninja 构建过，没有测试 MSVC。

```powershell
cmake -S native -B native/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build native/build
ctest --test-dir native/build --output-on-failure
```

也可以用 CLion 打开 `native/CMakeLists.txt`。

要支持 32 位 Windows，用 32 位 MinGW（例如 [w64devkit](https://github.com/skeeto/w64devkit) 的 x86 版）把同一个工程再构建一次，然后给 64 位构建加上 `-DJY_X86_BUILD=<32 位构建目录>`，工具包里会多出 `x86` 文件夹。

加了 `-DJY_X86_BUILD` 时还会生成 `native/build/release`：单个 `setup.exe`（里面有 64 位和 32 位两套程序）和 `make-iso.ps1`。

在任何电脑上都可以安全预览界面，演示模式使用虚构的磁盘和镜像，不会写入任何东西：

```powershell
native/build/jy_install_gui.exe --demo
```

## 目录

| 路径 | 内容 |
| --- | --- |
| [native/install](native/install/) | 安装引擎、任务格式、真实系统接口、模拟自测 |
| [native/gui](native/gui/) | Win32 图形界面 |
| [native/setup](native/setup/) | 单文件 `setup.exe`、图标、把安装器放进 ISO 的脚本 |
| [native/common](native/common/) | 分区身份格式与匹配 |
| [native/vm-test](native/vm-test/) | 虚拟机测试说明和脚本 |
| [outputs/JY-System-Installer](outputs/JY-System-Installer/) | 早期 Python 原型：识别 ISO、生成模拟计划，不含安装功能 |
| [outputs](outputs/) | 程序文本清单与 Python 原型 |

Python 原型的测试（需要 Python 3；读取真实 ISO 另需 7-Zip）：

```powershell
cd outputs/JY-System-Installer
python -B -m unittest -q
```

## 参与开发

请先阅读 [AGENTS.md](AGENTS.md) 的安全约束：分区、格式化、部署和启动配置的测试只能在使用可丢弃虚拟磁盘的隔离虚拟机里进行，禁止直通物理磁盘。[HISTORY.md](native/vm-test/HISTORY.md) 记录了验收过程。

仓库不包含任何 Windows 镜像或第三方程序。Windows 是 Microsoft 的商标，本项目与 Microsoft 无关。
