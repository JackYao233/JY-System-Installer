"""Conservative prototype checks against explicit fictional machine profiles."""
import math

GIB = 1024 ** 3
PROFILES = {
    'uefi64': {'name': '模拟：64 位电脑 · UEFI x64', 'cpu': 'x64', 'firmware': 'x64'},
    'uefi32': {'name': '模拟：32 位电脑 · UEFI x86', 'cpu': 'x86', 'firmware': 'x86'},
    'bios64': {'name': '模拟：64 位电脑 · Legacy BIOS', 'cpu': 'x64', 'firmware': 'bios'},
}

def check_plan(plan, profile_id):
    if profile_id not in PROFILES:
        raise ValueError('未知的模拟电脑配置。')
    profile = PROFILES[profile_id]
    images = plan['iso_inspection'].get('images', [])
    selected = plan.get('selected_image_index')
    if selected is not None:
        images = [image for image in images if image.get('index') == selected]
    checks = []
    def add(name, passed, detail):
        checks.append({'name': name, 'passed': passed, 'detail': detail})
    add('部署索引', len(images) == 1, '已确定唯一部署索引。' if len(images) == 1 else '请在镜像版本列表中选择有效索引，再重新检查。')
    required = None
    if len(images) == 1:
        item = images[0]
        arch = item.get('architecture')
        add('CPU 架构', arch in ('x86', 'x64') and (arch == 'x86' or profile['cpu'] == 'x64'),
            f"镜像 {arch}；模拟 CPU {profile['cpu']}。")
        compatible = profile['firmware'] == 'bios' or arch == profile['firmware']
        add('固件架构初筛', compatible, '按当前原型规则检查；通过仍需验证 WinPE 和系统启动。')
        expanded = item.get('expanded_bytes')
        if isinstance(expanded, int) and not isinstance(expanded, bool) and expanded > 0:
            # Project policy, not a claim about Windows official requirements.
            reserve = max(10 * GIB, math.ceil(expanded * 0.25))
            required = math.ceil((expanded + reserve) / GIB)
            capacity = plan['target']['capacity_gib']
            add('目标容量估算', capacity >= required,
                f'展开 {expanded / GIB:.2f} GiB + 预留 {reserve / GIB:.2f} GiB，向上取整需 {required} GiB；目标 {capacity} GiB。目标按清空后计算。')
        else:
            add('目标容量估算', False, '缺少有效展开大小，不能判定空间足够。')
    boot_files = plan['iso_inspection'].get('boot_files', [])
    needed = {'x64': 'efi/boot/bootx64.efi', 'x86': 'efi/boot/bootia32.efi', 'bios': 'boot/etfsboot.com'}[profile['firmware']]
    if 'boot_target' in plan:
        boot = plan['boot_target']
        expected = 'bios' if profile['firmware'] == 'bios' else 'uefi'
        matches = boot['type'] == expected
        detail = boot['name'] + ('，与模拟固件匹配。' if matches else '，与模拟固件不匹配，请更换引导分区。')
        add('引导分区', matches, detail)
    add('介质启动文件', needed in boot_files, f'需要 {needed}；存在只代表文件齐全。')
    return {'simulation_only': True, 'profile': dict(profile, id=profile_id),
            'passed': all(check['passed'] for check in checks),
            'required_target_gib': required, 'checks': checks,
            'limitations': ['预留空间是项目估算策略，不是 Windows 官方最低要求。',
                            '尚未检查暂存空间、分区格式、TPM、Secure Boot、驱动、加密及真实硬件。',
                            '检查通过不代表具备真实安装条件。']}
