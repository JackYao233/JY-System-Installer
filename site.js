const $ = selector => document.querySelector(selector);
const tabs = [...document.querySelectorAll('.demo-tabs button')];
let choice = 0, english = false;
const modes = [
  ['D: 新系统','D: New system','保留 C 盘，清空 D 盘并安装新系统。启动时可以选择系统。','Keep C: and erase D: for Windows. Choose a system at boot.'],
  ['C: 重装系统','C: Reinstall','清空 C 盘并重装 Windows。原系统和 C 盘上的文件都会被删除。','Erase C: and reinstall Windows. All files on C: will be lost.'],
  ['USB · 整盘','USB · Entire drive','清空并重新分区所选 USB 硬盘。保留电脑内置硬盘和启动菜单。','Erase and repartition the USB disk. Keep internal drives and the boot menu unchanged.']
];
function render() {
  const usb = choice === 2;
  tabs.forEach((tab,i) => tab.setAttribute('aria-pressed', i === choice));
  $('#keep').hidden = $('.legend span').hidden = choice !== 0;
  $('#disk').textContent = usb ? 'USB · Windows To Go' : (english ? 'Disk 0 · GPT' : '磁盘 0 · GPT');
  $('#size').textContent = choice ? '128 GB' : '256 GB';
  $('#volume').textContent = modes[choice][+english];
  $('#impact').textContent = modes[choice][2 + Number(english)];
}
tabs.forEach((tab,i) => tab.onclick = () => { choice = i; render(); });
const labels = document.querySelectorAll('[data-en]');
labels.forEach(el => el.dataset.zh = el.textContent);
function translate() {
  document.documentElement.lang = english ? 'en' : 'zh-CN';
  document.title = 'JY System Installer · ' + (english ? 'Windows installation tool' : 'Windows 系统安装工具');
  labels.forEach(el => el.textContent = english ? el.dataset.en : el.dataset.zh);
  $('.language').textContent = english ? '中文' : 'EN';
  render();
}
try { english = localStorage.getItem('installer-en') === 'true'; } catch {}
translate();
$('.language').onclick = () => {
  english = !english;
  translate();
  try { localStorage.setItem('installer-en', english); } catch {}
};
function menu(open) {
  $('#links').classList.toggle('open', open);
  $('.menu-toggle').setAttribute('aria-expanded', open);
}
$('.menu-toggle').onclick = () => menu(!$('#links').classList.contains('open'));
document.addEventListener('click', e => { if (!e.target.closest('.menu-toggle')) menu(false); });
document.addEventListener('keydown', e => { if (e.key === 'Escape') menu(false); });
