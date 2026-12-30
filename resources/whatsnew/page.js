// zepra://whatsnew: the music and pause buttons. Cats hold still while they are
// out of view, and all of them after a while without anyone at the page, so
// that a page left open costs nothing.
(function () {
  var QUIET_AFTER = 30000;   // ms
  var tune = document.getElementById('tune'), music = document.getElementById('music');
  var cats = document.getElementById('cats'), page = document.querySelector('.page');
  var paused = false, quiet = false, timer = 0;

  function show() {
    var on = !tune.paused;
    page.classList.toggle('playing', on);
    page.classList.toggle('rest', paused || quiet);
    music.textContent = on ? 'Stop music' : 'Play music';
    music.setAttribute('aria-pressed', String(on));
    cats.textContent = paused ? 'Wake cats' : 'Pause cats';
  }
  function someoneIsHere() {
    clearTimeout(timer);
    timer = setTimeout(function () { quiet = true; show(); }, QUIET_AFTER);
    if (quiet) { quiet = false; show(); }
  }

  tune.volume = 0.5;
  music.addEventListener('click', function () {
    if (!tune.paused) { tune.pause(); return; }
    var started = tune.play();
    if (started) started.catch(function () { music.textContent = 'Music cannot play here'; });
  });
  ['play', 'pause'].forEach(function (type) { tune.addEventListener(type, show); });
  cats.addEventListener('click', function () { paused = !paused; show(); });
  ['mousemove', 'keydown', 'wheel', 'scroll', 'touchstart'].forEach(function (type) {
    window.addEventListener(type, someoneIsHere, { passive: true });
  });
  someoneIsHere();

  if (!window.IntersectionObserver) return;
  var watcher = new IntersectionObserver(function (seen) {
    seen.forEach(function (entry) { entry.target.classList.toggle('rest', !entry.isIntersecting); });
  });
  document.querySelectorAll('.scene').forEach(function (scene) { watcher.observe(scene); });
})();
