"""Pure simulation planner. No disk discovery or installation operations."""
import os
from pathlib import Path

SAMPLE = os.environ.get('JY_SAMPLE_ISO', '')  # optional: ISO path prefilled in the window
TARGETS = {
    'current': {'name': '模拟磁盘 · 当前系统分区', 'capacity_gib': 120, 'free_gib': 45},
    'other': {'name': '模拟磁盘 · 第二系统分区', 'capacity_gib': 100, 'free_gib': 80},
    'small': {'name': '模拟磁盘 · 空间不足示例', 'capacity_gib': 16, 'free_gib': 8},
}

BOOT_TARGETS = {
    'esp': {'name': 'EFI 系统分区 · FAT32 / GPT', 'type': 'uefi'},
    'reserved': {'name': '活动系统保留分区 · NTFS / MBR', 'type': 'bios'},
}

def payload_label(payload):
    """Show the payload the inspection actually found, never a guessed file name."""
    return Path(payload).name if payload else '安装映像（载荷未确认）'


def make_plan(iso, mode, target_id, acknowledged, *, boot_id='esp', payload=None):
    if mode not in ('replace', 'dual'):
        raise ValueError('请选择安装方式。')
    if target_id not in TARGETS:
        raise ValueError('请选择模拟目标分区。')
    if boot_id not in BOOT_TARGETS:
        raise ValueError('请选择模拟引导分区。')
    path = Path(iso)
    if path.suffix.lower() != '.iso' or not path.is_file():
        raise ValueError('请选择可读取的 ISO 文件。')
    size = path.stat().st_size
    if size == 0:
        raise ValueError('ISO 文件为空。')
    if mode == 'dual' and target_id == 'current':
        raise ValueError('保留原系统时，不能选择当前系统分区。')
    if mode == 'replace' and target_id != 'current':
        raise ValueError('覆盖当前系统模式必须选择模拟的当前系统分区。')
    target = TARGETS[target_id]
    if not acknowledged:
        raise ValueError('请先确认已阅读目标分区的数据处理说明。')
    return {
        'product': 'JY System Installer', 'schema_version': 1,
        'report_type': 'simulation_plan',
        'simulation_only': True, 'executable': False,
        'iso': str(path), 'iso_bytes': size,
        'mode': mode, 'target': dict(target, id=target_id, simulated=True),
        'boot_target': dict(BOOT_TARGETS[boot_id], id=boot_id, simulated=True),
        'data_action': '清除目标分区原有内容（仅计划）',
        'checks': ['ISO 路径及大小已读取', '模拟目标与安装方式一致'],
        'unverified': ['ISO 完整性及可信来源', 'WIM 版本、架构、索引及展开大小',
                       '真实磁盘标识与源文件暂存位置', '固件和启动方式兼容性',
                       'BitLocker 状态', 'WinPE 驱动与可启动性', '双系统启动与故障恢复'],
        'steps': ['准备独立暂存空间（待设计）', '准备 WinPE 安装环境（待验证）',
                  '重启进入 WinPE（仅演示）', '重新核对目标磁盘与分区（仅演示）',
                  f'部署 {payload_label(payload)}（仅演示）',
                  '配置双系统启动菜单（仅演示）' if mode == 'dual' else '配置新系统启动（仅演示）',
                  '进入系统完成首次设置（仅演示）'],
    }
