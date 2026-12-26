import json
import queue
import threading
import tkinter as tk
from tkinter import ttk, filedialog, messagebox
from planner import BOOT_TARGETS, SAMPLE, TARGETS
from iso_inspector import inspect_iso
from preflight import PROFILES
from inspection_cache import InspectionCache
from report_text import describe_inspection, describe_plan
from session import Session

IDLE_TEXT = ('选择 ISO 后会直接读取镜像详情，查看镜像无需确认清除数据。\n'
             '如需模拟安装，再在下方选择安装方式和分区，确认后生成模拟计划。\n\n'
             '所有检查结果仅用于原型演示，不代表已具备真实安装条件。')


class Installer(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title('JY System Installer · 安全模拟原型')
        self.geometry('960x800')
        self.minsize(820, 720)
        self.configure(bg='#101827')
        style = ttk.Style(self)
        style.theme_use('clam')
        style.configure('TFrame', background='#101827')
        style.configure('TLabel', background='#101827', foreground='#edf2fa', font=('Microsoft YaHei UI', 10))
        style.configure('Title.TLabel', font=('Microsoft YaHei UI', 25, 'bold'))
        style.configure('Accent.TLabel', foreground='#67e8cc')
        style.configure('TRadiobutton', background='#101827', foreground='#edf2fa', font=('Microsoft YaHei UI', 10))
        style.configure('TCheckbutton', background='#101827', foreground='#edf2fa')
        style.configure('TButton', font=('Microsoft YaHei UI', 10), padding=9)
        style.configure('TLabelframe', background='#101827', bordercolor='#42516a')
        style.configure('TLabelframe.Label', background='#101827', foreground='#67e8cc', font=('Microsoft YaHei UI', 11, 'bold'))
        frame = ttk.Frame(self, padding=16)
        frame.pack(fill='both', expand=True)
        ttk.Label(frame, text='JY System Installer', style='Title.TLabel').pack(anchor='w')
        ttk.Label(frame, text='模拟模式 · 先只读查看镜像，再用虚构分区预览部署计划').pack(anchor='w')

        source = ttk.LabelFrame(frame, text='Windows 安装源 · 只读检查', padding=8)
        source.pack(fill='x', pady=5)
        row = ttk.Frame(source)
        row.pack(fill='x')
        self.iso = tk.StringVar(value=SAMPLE)
        ttk.Entry(row, textvariable=self.iso).pack(side='left', fill='x', expand=True, ipady=7)
        ttk.Button(row, text='浏览 ISO', command=self.browse).pack(side='left', padx=(10, 0))
        self.inspect_btn = ttk.Button(row, text='检查镜像', command=self.inspect)
        self.inspect_btn.pack(side='left', padx=(8, 0))
        self.rescan_btn = ttk.Button(row, text='重新读取', command=lambda: self.inspect(force=True))
        self.rescan_btn.pack(side='left', padx=(8, 0))
        self.image_area = ttk.Frame(source)
        self.image_area.pack(fill='x')
        self.image_choice = ttk.Combobox(self.image_area, state='readonly')
        self.image_choice.bind('<<ComboboxSelected>>', self.change_index)

        boot_area = ttk.LabelFrame(frame, text='引导分区 · 保存启动文件', padding=8)
        boot_area.pack(fill='x', pady=5)
        self.profile = ttk.Combobox(boot_area, state='readonly', values=[p['name'] for p in PROFILES.values()])
        self.profile.current(0)
        self.profile.pack(side='left', fill='x', expand=True)
        self.profile.bind('<<ComboboxSelected>>', self.change_profile)
        self.boot_choice = ttk.Combobox(boot_area, state='readonly', values=[v['name'] for v in BOOT_TARGETS.values()])
        self.boot_choice.current(0)
        self.boot_choice.pack(side='left', fill='x', expand=True, padx=(8, 0))
        self.boot_choice.bind('<<ComboboxSelected>>', self.change_option)

        destination = ttk.LabelFrame(frame, text='Windows 安装分区 · 写入所选系统', padding=8)
        destination.pack(fill='x', pady=5)
        modes = ttk.Frame(destination)
        modes.pack(fill='x')
        self.mode = tk.StringVar(value='replace')
        for value, label in [('replace', '覆盖当前系统'), ('dual', '保留原系统，安装第二个系统')]:
            ttk.Radiobutton(modes, text=label, variable=self.mode, value=value, command=self.change_mode).pack(side='left', padx=(0, 12))
        target_area = ttk.Frame(destination, padding=(0, 6))
        target_area.pack(fill='x')
        self.current_target = ttk.Label(target_area, text=TARGETS['current']['name'] + ' · 将覆盖此分区')
        self.current_target.pack(anchor='w')
        self.target_ids = [key for key in TARGETS if key != 'current']
        self.target = ttk.Combobox(target_area, state='readonly', values=[TARGETS[key]['name'] for key in self.target_ids])
        self.target.current(0)
        self.target.bind('<<ComboboxSelected>>', self.change_option)

        self.ack = tk.BooleanVar(value=False)
        self.ack_box = ttk.Checkbutton(frame, text='我已了解：目标分区原有内容将被清除；保留原系统仅指保留另一系统分区。',
                                       variable=self.ack, command=self.change_ack)
        self.ack_box.pack(anchor='w', pady=12)
        row = ttk.Frame(frame)
        row.pack(fill='x', pady=(0, 10))
        self.plan_btn = ttk.Button(row, text='生成模拟安装计划', command=self.build_plan)
        self.plan_btn.pack(side='left')
        self.export_btn = ttk.Button(row, text='导出报告', command=self.export)
        self.export_btn.pack(side='left', padx=10)
        self.output = tk.Text(frame, bg='#19263b', fg='#edf2fa', insertbackground='white', font=('Microsoft YaHei UI', 10),
                              wrap='word', relief='flat', padx=14, pady=12)
        self.output.pack(fill='both', expand=True)

        self.session = Session()
        self.session.set_iso(self.iso.get())
        self.results = queue.Queue()
        self.cache = InspectionCache(inspect_iso)
        self.iso.trace_add('write', self.change_iso)
        self.after(100, self.poll_results)
        self.refresh()

    # -- view -------------------------------------------------------------
    def show(self, text):
        self.output.configure(state='normal')
        self.output.delete('1.0', 'end')
        self.output.insert('end', text)
        self.output.configure(state='disabled')

    def refresh(self, notice=None):
        """Redraw text, index list and button states from the session."""
        s = self.session
        self.ack.set(s.acknowledged)
        if s.plan:
            text = describe_plan(s.plan)
        elif s.busy:
            text = '正在读取 ISO 结构及 WIM 元数据……\n大镜像可能需要数分钟，不会挂载镜像或执行其中的程序。'
        elif s.error:
            text = '无法读取镜像\n\n' + s.error
        elif s.inspection:
            text = describe_inspection(s.inspection, iso=s.identity[0], iso_bytes=s.identity[3],
                                       selected_index=s.selected_index, reused=s.reused)
        else:
            text = IDLE_TEXT
        self.show((notice + '\n\n' if notice else '') + text)
        self.refresh_index_list()
        busy_state = 'disabled' if s.busy else 'normal'
        self.inspect_btn.configure(state=busy_state)
        self.rescan_btn.configure(state=busy_state)
        blocked = s.plan_blocker() is not None
        self.ack_box.state(['disabled'] if blocked else ['!disabled'])
        self.plan_btn.configure(state='disabled' if blocked else 'normal')
        self.export_btn.configure(state='normal' if (s.plan or s.inspection) and not s.busy else 'disabled')

    def refresh_index_list(self):
        s = self.session
        images = s.inspection.get('images', []) if s.inspection else []
        if len(images) > 1:
            self.image_choice.configure(values=[f"索引 {item['index']} · {item['name']} · {item['architecture']}" for item in images])
            if s.selected_index in s.image_indices:
                self.image_choice.current(s.image_indices.index(s.selected_index))
            else:
                self.image_choice.set('请选择要安装的版本')
            self.image_choice.pack(fill='x', pady=4)
        else:
            self.image_choice.set('')
            self.image_choice.pack_forget()

    # -- events -----------------------------------------------------------
    def change_iso(self, *_):
        if self.session.set_iso(self.iso.get()):
            self.refresh()

    def browse(self):
        path = filedialog.askopenfilename(filetypes=[('系统镜像', '*.iso')])
        if path:
            self.iso.set(path)
            self.inspect()

    def inspect(self, force=False):
        iso = self.iso.get()
        token = self.session.begin_inspection(iso)
        def worker():
            try:
                report, reused, identity = self.cache.read(iso, force=force)
                self.results.put((token, report, reused, identity, None))
            except Exception as error:
                self.results.put((token, None, False, None, str(error)))
        threading.Thread(target=worker, daemon=True).start()
        self.refresh()

    def poll_results(self):
        try:
            while True:
                token, report, reused, identity, error = self.results.get_nowait()
                # Late results for an older ISO or an older read are dropped by the session.
                if error:
                    used = self.session.fail_inspection(token, error)
                else:
                    used = self.session.finish_inspection(token, report, reused, identity)
                if used:
                    self.refresh()
        except queue.Empty:
            pass
        self.after(100, self.poll_results)

    def change_index(self, *_):
        choice = self.image_choice.current()
        if 0 <= choice < len(self.session.image_indices):
            self.session.select_index(self.session.image_indices[choice])
        self.refresh()

    def change_mode(self):
        if self.mode.get() == 'replace':
            self.target.pack_forget()
            self.current_target.pack(anchor='w')
        else:
            self.current_target.pack_forget()
            self.target.pack(fill='x')
        self.change_option()

    def change_profile(self, *_):
        firmware = list(PROFILES.values())[self.profile.current()]['firmware']
        boot_id = 'reserved' if firmware == 'bios' else 'esp'
        self.boot_choice.current(list(BOOT_TARGETS).index(boot_id))
        self.change_option()

    def change_option(self, *_):
        had_confirmation = self.session.acknowledged or self.session.plan
        self.session.options_changed()
        self.refresh('选项已更改，之前的确认和计划已撤销。' if had_confirmation else None)

    def change_ack(self):
        self.session.acknowledge(self.ack.get())
        self.refresh()

    def build_plan(self):
        mode = self.mode.get()
        target_id = 'current' if mode == 'replace' else self.target_ids[self.target.current()]
        try:
            self.session.build_plan(mode, target_id, list(BOOT_TARGETS)[self.boot_choice.current()],
                                    list(PROFILES)[self.profile.current()])
        except (ValueError, OSError) as error:
            self.refresh('无法生成计划：' + str(error))
            return
        self.refresh()

    def export(self):
        try:
            data = self.session.export_data()
        except ValueError as error:
            messagebox.showerror('无法导出', str(error))
            return
        name = 'jy-simulation-plan.json' if data['report_type'] == 'simulation_plan' else 'jy-inspection-report.json'
        path = filedialog.asksaveasfilename(defaultextension='.json', initialfile=name, filetypes=[('模拟报告', '*.json')])
        if path:
            try:
                with open(path, 'w', encoding='utf-8') as stream:
                    json.dump(data, stream, ensure_ascii=False, indent=2)
            except OSError as error:
                messagebox.showerror('导出失败', str(error))
                return
            messagebox.showinfo('已导出', '报告已保存，其中不包含可执行安装指令。')


if __name__ == '__main__':
    Installer().mainloop()
