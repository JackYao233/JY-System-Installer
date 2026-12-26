"""Plain-text views of inspection results and simulation plans."""

GIB = 1024 ** 3


def _gib(value):
    return f'{value / GIB:.2f} GiB' if isinstance(value, int) and value > 0 else '未知'


def describe_image(image):
    return (f"索引 {image['index']}：{image['name']} · {image['architecture']}"
            f" · 版本 {image.get('version') or '未知'}"
            f" · {image.get('edition') or '版本类型未知'}"
            f" · 展开 {_gib(image.get('expanded_bytes'))}")


def describe_legacy(inspection):
    return ('已发现 Vista 以前的安装介质特征 · 仅识别\n\n'
            + '\n\n'.join(item['name'] + '（推测）\n架构线索：' + (item['architecture'] or '未确认')
                          + '\n依据：' + ', '.join(item['evidence']) for item in inspection['candidates'])
            + '\n\n' + inspection['note']
            + '\n\n这类介质不进入当前 WIM 部署流程，尚未实现旧版系统安装。可导出识别报告。')


def describe_inspection(inspection, *, iso, iso_bytes, selected_index, reused):
    if inspection.get('media_family') == 'legacy':
        return describe_legacy(inspection)
    images = inspection.get('images', [])
    if selected_index is not None:
        choice = f'索引 {selected_index}'
    else:
        choice = '尚未选择，请在上方版本列表中选择'
    return ('镜像检查完成 · 仅查看，未生成安装计划\n\n'
            + f'安装源：{iso}\n大小：{_gib(iso_bytes)}\n'
            + f"安装载荷：{inspection['payload']}（{_gib(inspection.get('payload_bytes'))}）\n"
            + f"介质启动文件：{', '.join(inspection.get('boot_files') or []) or '未发现'}\n"
            + ('读取方式：复用本次会话结果（非完整性验证）\n' if reused else '读取方式：重新读取镜像\n')
            + f'\n镜像版本（共 {len(images)} 个）\n'
            + '\n'.join(describe_image(image) for image in images) + '\n'
            + f'选定索引：{choice}\n\n'
            + inspection['note']
            + '\n\n如需模拟安装：在下方选择安装方式和分区，勾选数据清除确认后生成模拟计划。')


def describe_plan(plan):
    preflight = plan['preflight']
    status = '模拟检查通过 · 不可用于执行安装' if preflight['passed'] else '模拟检查未通过 · 以下为阻止原因和待办草案'
    images = plan['iso_inspection'].get('images', [])
    selected = [image for image in images if image.get('index') == plan.get('selected_image_index')]
    return (status + '\n\n'
            + f"安装源：{plan['iso']}\n大小：{_gib(plan['iso_bytes'])}\n"
            + f"安装载荷：{plan['iso_inspection']['payload']}\n"
            + f"安装版本：{describe_image(selected[0]) if selected else '尚未选择'}\n"
            + f"引导分区：{plan['boot_target']['name']}\nWindows 安装分区：{plan['target']['name']}\n"
            + '\n安装前检查（模拟）\n'
            + '\n'.join(('通过' if check['passed'] else '阻止') + ' · ' + check['name'] + '：' + check['detail']
                        for check in preflight['checks'])
            + '\n' + '\n'.join(preflight['limitations']) + '\n\n'
            + '数据处理：' + plan['data_action'] + '\n\n计划步骤\n'
            + '\n'.join(f'{i + 1}. {step}' for i, step in enumerate(plan['steps']))
            + '\n\n真实安装前仍需验证\n' + '\n'.join('• ' + item for item in plan['unverified']))
