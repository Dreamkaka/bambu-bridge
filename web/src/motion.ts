const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
const mech = 'cubic-bezier(0.7, 0, 0.2, 1)';
const snap = 'cubic-bezier(0.16, 1, 0.3, 1)';
const running = new Set<Animation>();
const byElement = new WeakMap<Element, Animation>();

export function cancelMotion(el: Element) {
  byElement.get(el)?.cancel();
}

export function playMotion(el: Element, frames: Keyframe[], duration: number, easing = mech) {
  cancelMotion(el);
  if (reducedMotion.matches || typeof el.animate !== 'function') return;
  const animation = el.animate(frames, { duration, easing });
  byElement.set(el, animation);
  running.add(animation);
  const cleanup = () => {
    running.delete(animation);
    if (byElement.get(el) === animation) byElement.delete(el);
  };
  void animation.finished.then(cleanup, cleanup);
}

export function revealNotice(el: HTMLElement) {
  playMotion(el, [{ clipPath: 'inset(0 100% 0 0)' }, { clipPath: 'inset(0)' }], 280);
}

export function moveTool(el: HTMLElement, mounted: boolean) {
  playMotion(el, mounted ? [{ transform: 'translateY(5px)' }, { transform: 'none' }]
    : [{ transform: 'translateY(-4px)' }, { transform: 'none' }], mounted ? 280 : 180, mounted ? snap : mech);
  const badge = el.querySelector('.tool-clamped');
  if (badge instanceof HTMLElement) revealNotice(badge);
}

export function wireTheme(button: HTMLButtonElement) {
  const html = document.documentElement;
  const system = matchMedia('(prefers-color-scheme: dark)');
  const mode = () => html.dataset.theme || (system.matches ? 'dark' : 'light');
  const sync = () => button.setAttribute('aria-pressed', String(mode() === 'dark'));
  let transition: ViewTransition | undefined;
  const clear = () => {
    html.classList.remove('ef-theming');
    for (const name of ['--theme-origin', '--theme-radius', '--theme-duration']) html.style.removeProperty(name);
  };
  let requested: 'dark' | 'light' | undefined;
  reducedMotion.addEventListener('change', () => { if (reducedMotion.matches) transition?.skipTransition(); });
  system.addEventListener('change', sync);
  button.addEventListener('click', (event) => {
    const next = (requested ?? mode()) === 'dark' ? 'light' : 'dark';
    const flip = () => {
      html.dataset.theme = next;
      try { localStorage.setItem('theme', next); } catch { /* Storage can be blocked. */ }
      sync();
    };
    // Collapse rapid toggles to a direct update instead of stacking snapshots.
    if (transition) {
      requested = undefined;
      const pending = transition;
      transition = undefined;
      pending.skipTransition();
      clear();
      flip();
      return;
    }
    if (reducedMotion.matches || !document.startViewTransition) { flip(); return; }
    const box = button.getBoundingClientRect();
    const x = event.detail ? event.clientX : box.left + box.width / 2;
    const y = event.detail ? event.clientY : box.top + box.height / 2;
    const radius = Math.hypot(Math.max(x, innerWidth - x), Math.max(y, innerHeight - y));
    html.style.setProperty('--theme-origin', `${x}px ${y}px`);
    html.style.setProperty('--theme-radius', `${radius}px`);
    requested = next;
    html.style.setProperty('--theme-duration', `${Math.max(240, Math.min(600, radius / 3))}ms`);
    html.classList.add('ef-theming');
    const nextTransition = document.startViewTransition(() => { if (transition === nextTransition) flip(); });
    transition = nextTransition;
    const done = () => {
      if (transition !== nextTransition) return;
      transition = undefined;
      requested = undefined;
      clear();
    };
    void nextTransition.ready.catch(() => {}); // Skipping rejects ready, not the theme change.
    void nextTransition.finished.then(done, done);
  });
}

reducedMotion.addEventListener('change', () => {
  if (reducedMotion.matches) for (const animation of running) animation.cancel();
});
