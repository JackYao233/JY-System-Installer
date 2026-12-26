"""UI-independent prototype state: inspect the image first, plan installation second.

Viewing an image needs no data-clearing confirmation. The confirmation only
belongs to the plan stage and is revoked whenever a key choice changes.
Nothing here enumerates or touches real disks; every exported report stays
simulation-only and non-executable.
"""
from copy import deepcopy
from inspection_cache import file_identity
from planner import make_plan
from preflight import check_plan

WIM_UNVERIFIED = 'WIM 版本、架构、索引及展开大小'


class Session:
    def __init__(self):
        self.iso = None
        self.token = 0           # increases on every ISO change and every new read
        self.pending = None      # token of the read whose result is still wanted
        self.carried_index = None
        self.inspection = None
        self.identity = None
        self.reused = False
        self.selected_index = None
        self.error = None
        self.acknowledged = False
        self.plan = None

    # -- confirmation ---------------------------------------------------
    def revoke(self):
        """Drop the data-clearing confirmation and any plan built on it."""
        self.acknowledged = False
        self.plan = None

    def options_changed(self):
        """Mode, target, boot partition or machine profile changed."""
        self.revoke()

    def acknowledge(self, value):
        self.acknowledged = bool(value)
        self.plan = None

    # -- inspection -----------------------------------------------------
    @property
    def busy(self):
        return self.pending is not None

    def _clear_inspection(self):
        self.inspection = self.identity = self.error = None
        self.reused = False
        self.selected_index = None
        self.revoke()

    def set_iso(self, iso):
        """Switching ISO makes every in-flight result for the old one stale."""
        if iso == self.iso:
            return False
        self.iso = iso
        self.token += 1
        self.pending = None
        self.carried_index = None
        self._clear_inspection()
        return True

    def begin_inspection(self, iso):
        """Return the token the background reader must hand back with its result."""
        self.set_iso(iso)
        self.carried_index = self.selected_index
        self.token += 1
        self.pending = self.token
        self._clear_inspection()
        return self.token

    def finish_inspection(self, token, report, reused, identity):
        """Accept a result only if it answers the latest request; return whether it was used."""
        if token != self.pending:
            return False
        self.pending = None
        indices = [image.get('index') for image in report.get('images', [])]
        if len(indices) == 1:
            selected = indices[0]
        elif reused and self.carried_index in indices:
            # Same file state as before, so the earlier explicit choice still applies.
            selected = self.carried_index
        else:
            # A fresh read must not inherit a choice made against older metadata.
            selected = None
        self.carried_index = None
        self.inspection, self.reused, self.identity = deepcopy(report), reused, identity
        self.selected_index = selected
        return True

    def fail_inspection(self, token, error):
        if token != self.pending:
            return False
        self.pending = None
        self.carried_index = None
        self.error = str(error)
        return True

    @property
    def is_legacy(self):
        return bool(self.inspection) and self.inspection.get('media_family') == 'legacy'

    @property
    def image_indices(self):
        if not self.inspection:
            return []
        return [image.get('index') for image in self.inspection.get('images', [])]

    def select_index(self, index):
        if index not in self.image_indices:
            raise ValueError('所选索引不在当前镜像中。')
        if index != self.selected_index:
            self.selected_index = index
            self.revoke()

    # -- plan -----------------------------------------------------------
    def plan_blocker(self):
        """Reason why no plan can be built yet, or None."""
        if self.busy:
            return '正在读取镜像，请稍候。'
        if self.inspection is None:
            return '请先检查镜像。'
        if self.is_legacy:
            return '旧版介质仅支持识别，不生成安装计划。'
        if self.selected_index is None:
            return '镜像包含多个版本，请先选择要安装的索引。'
        return None

    def build_plan(self, mode, target_id, boot_id, profile_id):
        blocker = self.plan_blocker()
        if blocker:
            raise ValueError(blocker)
        try:
            unchanged = file_identity(self.iso) == self.identity
        except OSError:
            unchanged = False
        if not unchanged:
            self._clear_inspection()
            raise ValueError('镜像文件在检查后发生变化或无法访问，请重新读取镜像。')
        plan = make_plan(self.iso, mode, target_id, self.acknowledged,
                         boot_id=boot_id, payload=self.inspection.get('payload'))
        plan['iso_inspection'] = deepcopy(self.inspection)
        plan['inspection_reused'] = self.reused
        plan['selected_image_index'] = self.selected_index
        plan['checks'].append('ISO 结构检查通过，WIM 自述元数据已读取')
        plan['unverified'] = [item for item in plan['unverified'] if item != WIM_UNVERIFIED]
        plan['unverified'].append('WIM 自述信息与实际系统内容的一致性')
        plan['preflight'] = check_plan(plan, profile_id)
        self.plan = plan
        return deepcopy(plan)

    # -- export ---------------------------------------------------------
    def inspection_report(self):
        if self.inspection is None:
            raise ValueError('还没有可导出的镜像检查结果。')
        return {'product': 'JY System Installer', 'schema_version': 1,
                'report_type': 'inspection',
                'simulation_only': True, 'executable': False,
                'iso': self.identity[0], 'iso_bytes': self.identity[3],
                'iso_inspection': deepcopy(self.inspection),
                'inspection_reused': self.reused,
                'selected_image_index': self.selected_index}

    def export_data(self):
        """The plan when one is current, otherwise the inspection report."""
        data = deepcopy(self.plan) if self.plan else self.inspection_report()
        if data.get('simulation_only') is not True or data.get('executable') is not False:
            raise ValueError('报告缺少模拟标记，拒绝导出。')
        return data
