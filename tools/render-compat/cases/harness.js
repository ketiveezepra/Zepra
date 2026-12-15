// Lays the page's cases out in a fixed 4-column board and reports their geometry.
// Every <div class="case" data-case="name"> is 340x180; elements marked data-m are measured
// relative to their case, data-cs="prop,prop" also reports computed values.
(function () {
  function run() {
    var cases = document.querySelectorAll('.case'), out = {};
    for (var i = 0; i < cases.length; i++) {
      cases[i].style.left = (10 + (i % 4) * 345) + 'px';
      cases[i].style.top = (10 + Math.floor(i / 4) * 185) + 'px';
    }
    for (i = 0; i < cases.length; i++) {
      var c = cases[i], o = c.getBoundingClientRect(), res = { at: [o.left, o.top], m: [], cs: [] };
      var ms = c.querySelectorAll('[data-m]');
      for (var j = 0; j < ms.length; j++) {
        var r = ms[j].getBoundingClientRect();
        res.m.push([r.left - o.left, r.top - o.top, r.width, r.height].map(function (v) { return Math.round(v * 10) / 10; }));
      }
      var cs = c.querySelectorAll('[data-cs]');
      for (j = 0; j < cs.length; j++) {
        var st = getComputedStyle(cs[j]), names = cs[j].getAttribute('data-cs').split(',');
        for (var k = 0; k < names.length; k++) res.cs.push(names[k] + '=' + st.getPropertyValue(names[k]));
      }
      out[c.getAttribute('data-case')] = res;
    }
    var x = new XMLHttpRequest();
    x.open('POST', '/' + location.search.slice(1));
    x.send(JSON.stringify(out));
  }
  if (document.readyState === 'complete') run(); else window.addEventListener('load', run);
})();
