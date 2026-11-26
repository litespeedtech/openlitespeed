/* Native autoindex page behavior. This file may be customized locally. */
(function () {
    'use strict';
    var table = document.getElementById('table-content');
    if (!table) return;

    if (typeof Tablesort !== 'undefined') {
        new Tablesort(table);
        table.tHead.addEventListener('click', function (event) {
            if (event.target.closest('a')) event.preventDefault();
        });
    }

    var filter = document.getElementById('filter-keyword');
    if (filter) {
        filter.addEventListener('input', function () {
            var keyword = filter.value.toLowerCase();
            table.querySelectorAll('tr.entry').forEach(function (row) {
                var name = row.cells[0].getAttribute('data-sort').toLowerCase();
                row.hidden = name.indexOf(keyword) === -1;
            });
        });
    }
}());
