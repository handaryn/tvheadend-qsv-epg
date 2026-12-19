/*
 * Commercial detection (comskip)
 *
 * Note: titles, file names and the comskip output must be encoded, when they
 *       are shown as HTML.
 */

tvheadend.comskip = function(panel, index)
{
    var CUSTOM = 'custom';
    var METHODS = [
        ['black_frame',  _('Black frame')],
        ['logo',         _('Channel logo')],
        ['scene_change', _('Scene change')],
        ['silence',      _('Silence')],
        ['aspect_ratio', _('Aspect ratio')]
    ];
    var METHOD_BITS = {
        black_frame: 1, logo: 2, scene_change: 4, aspect_ratio: 32, silence: 64
    };
    var STATES = {
        queued:    _('Queued'),
        running:   _('Running'),
        done:      _('Finished'),
        failed:    _('Failed'),
        cancelled: _('Cancelled')
    };
    var COLORS = { running: '#1c5fa8', done: '#2a7a2a', failed: '#b02020' };

    var encode = Ext.util.Format.htmlEncode;
    var mpanel = null;
    var timer = null;
    var active = false;
    var poll = Ext.emptyFn;    /* set by the builder */

    function error(msg) {
        Ext.MessageBox.show({
            title: _('Comskip'),
            msg: encode(msg),
            buttons: Ext.Msg.OK,
            icon: Ext.MessageBox.ERROR
        });
    }

    function decode(d) {
        try {
            return Ext.decode(d.responseText);
        } catch (e) {
            return { error: _('Invalid response from the server') };
        }
    }

    function api(method, data, success) {
        tvheadend.Ajax({
            url: 'api/comskip/' + method,
            jsonData: data,
            success: function(d) {
                var r = decode(d);
                if (r.success)
                    success(r);
                else
                    error(r.error);
            },
            failure: function(d) {
                error(d.statusText || _('The request failed'));
            }
        });
    }

    function builder() {
        active = true;
        if (mpanel) {
            /* the tab is not visible yet */
            clearTimeout(timer);
            timer = setTimeout(poll, 100);
            return;
        }

        var presets = {};
        var detect = 0;        /* including the methods without a checkbox */
        var jobs = [];
        var selected = null;   /* the job shown in the log, null = newest */

        /*
         * Status
         */

        var banner = new Ext.BoxComponent({
            autoEl: { tag: 'div' },
            style: 'padding: 8px 10px; margin-bottom: 8px; border: 1px solid #b5b8c8;' +
                   'background: #fff; color: #222; font: 12px/1.6 arial, helvetica, sans-serif'
        });

        function status_update(r) {
            var html = r.bin_found ?
                '<b style="color: #2a7a2a">' + _('Comskip was found') + '</b>: ' +
                    encode(r.bin_path) :
                '<b style="color: #b02020">' + _('Comskip was not found') + '</b>: ' +
                    encode(r.bin_path) + ' &ndash; ' +
                    _('install it or set the path in the advanced settings.');
            html += '<br>' + (r.enabled ?
                _('Finished recordings are processed automatically.') :
                _('Automatic processing is off.')) + ' ' +
                String.format(_('Running: {0}, queued: {1}'), r.running, r.queued);
            banner.update(html);
            runButton.setDisabled(!r.bin_found);
            jobs_update(r.jobs);
        }

        /*
         * Settings
         */

        var enabled = new Ext.form.Checkbox({
            fieldLabel: _('Enabled'),
            boxLabel: _('Run comskip automatically on each finished recording')
        });

        var preset = new Ext.form.ComboBox({
            fieldLabel: _('Preset'),
            width: 250,
            mode: 'local',
            triggerAction: 'all',
            editable: false,
            forceSelection: true,
            store: [
                ['uk_freeview',  _('UK Freeview / Freesat')],
                ['us_broadcast', _('US broadcast')],
                ['gentle',       _('Gentle (fewer false positives)')],
                ['aggressive',   _('Aggressive')],
                [CUSTOM,         _('Custom comskip.ini')]
            ],
            listeners: {
                select: function() {
                    var p = presets[preset.getValue()];
                    if (p) {
                        detect_set(p.detect_method);
                        minBreak.setValue(p.min_commercial_break);
                        maxBreak.setValue(p.max_commercial_break);
                        padding.setValue(p.padding);
                    }
                    custom_update();
                }
            }
        });

        var edl = new Ext.form.Checkbox({
            boxLabel: _('Kodi .edl file')
        });
        var chapters = new Ext.form.Checkbox({
            boxLabel: _('Chapters (.ffmeta) and frame list (.txt)')
        });

        var methods = {};
        var methodItems = [];
        Ext.each(METHODS, function(m) {
            methods[m[0]] = new Ext.form.Checkbox({ boxLabel: m[1] });
            methodItems.push(methods[m[0]]);
        });

        function detect_set(v) {
            detect = v;
            for (var k in methods)
                methods[k].setValue((v & METHOD_BITS[k]) !== 0);
        }

        function detect_get() {
            var v = detect;
            for (var k in methods)
                v = methods[k].getValue() ? v | METHOD_BITS[k] : v & ~METHOD_BITS[k];
            return v;
        }

        function number(label, min, max) {
            return new Ext.form.NumberField({
                fieldLabel: label,
                width: 70,
                allowBlank: false,
                allowDecimals: false,
                minValue: min,
                maxValue: max
            });
        }

        var minBreak = number(_('Shortest break (seconds)'), 1, 3600);
        var maxBreak = number(_('Longest break (seconds)'), 1, 7200);
        var padding = number(_('Padding (seconds)'), 0, 60);
        var concurrent = number(_('Recordings at once'), 1, 8);
        var nice = number(_('Nice level (19 = lowest priority)'), 0, 19);

        var outputGroup = new Ext.form.CheckboxGroup({
            fieldLabel: _('Output'), columns: 1, width: 400,
            items: [edl, chapters]
        });
        var methodGroup = new Ext.form.CheckboxGroup({
            fieldLabel: _('Detection'), columns: 3, width: 400,
            items: methodItems
        });

        var bin = new Ext.form.TextField({
            fieldLabel: _('Comskip binary'),
            width: 400,
            emptyText: 'comskip'
        });
        var iniPath = new Ext.form.TextField({
            fieldLabel: _('comskip.ini path'),
            width: 400
        });
        var ini = new Ext.form.TextArea({
            hideLabel: true,
            anchor: '100%',
            height: 320,
            style: 'font-family: monospace; white-space: pre; overflow: auto'
        });
        var iniNote = new Ext.form.DisplayField({ hideLabel: true });

        var advanced = new Ext.form.FieldSet({
            title: _('Advanced'),
            collapsible: true,
            collapsed: true,
            items: [bin, iniPath, iniNote, ini]
        });

        /* The guided settings are not used for the custom text */
        function custom_update() {
            var c = preset.getValue() === CUSTOM;
            Ext.each([outputGroup, methodGroup, minBreak, maxBreak, padding],
                function(f) { f.setDisabled(c); });
            ini.setReadOnly(!c);
            iniNote.setValue(c ?
                _('This text is saved as it is.') :
                _('Generated from the settings above on save. Select the custom preset to edit the text.'));
            if (c)
                advanced.expand();
        }

        function load_done(r) {
            var c = r.config;
            presets = {};
            Ext.each(r.presets, function(p) { presets[p.id] = p; });
            enabled.setValue(c.enabled);
            preset.setValue(c.preset);
            edl.setValue(c.output_edl);
            chapters.setValue(c.output_chapters);
            detect_set(c.detect_method);
            minBreak.setValue(c.min_commercial_break);
            maxBreak.setValue(c.max_commercial_break);
            padding.setValue(c.padding);
            concurrent.setValue(c.max_concurrent);
            nice.setValue(c.nice_level);
            bin.setValue(c.comskip_bin);
            iniPath.setValue(c.ini_path);
            ini.setValue(r.ini);
            custom_update();
            status_update(r);
            if (r.ini_error)
                error(c.ini_path + ': ' + r.ini_error);
        }

        function load() {
            api('load', {}, load_done);
        }

        function save() {
            var valid = true;
            Ext.each([minBreak, maxBreak, padding, concurrent, nice], function(f) {
                valid = (f.disabled || f.isValid()) && valid;
            });
            if (!valid)
                return error(_('Some of the values are not valid.'));
            var data = {
                enabled: enabled.getValue(),
                preset: preset.getValue(),
                output_edl: edl.getValue(),
                output_chapters: chapters.getValue(),
                detect_method: detect_get(),
                min_commercial_break: minBreak.getValue(),
                max_commercial_break: maxBreak.getValue(),
                padding: padding.getValue(),
                max_concurrent: concurrent.getValue(),
                nice_level: nice.getValue(),
                comskip_bin: bin.getValue().trim(),
                ini_path: iniPath.getValue().trim()
            };
            if (data.detect_method === 0 && data.preset !== CUSTOM)
                return error(_('Select at least one detection method.'));
            if (data.detect_method === 0)
                delete data.detect_method;
            if (data.preset === CUSTOM)
                data.raw_ini = ini.getValue();
            api('save', data, function(r) {
                load_done(r);
                if (r.backup)
                    Ext.MessageBox.alert(_('Comskip'),
                        _('The previous comskip.ini was kept as') + ' ' +
                        encode(r.backup));
            });
        }

        /*
         * Manual run
         */

        var recStore = new Ext.data.JsonStore({
            url: 'api/dvr/entry/grid_finished',
            baseParams: { start: 0, limit: 5000, sort: 'start_real', dir: 'DESC' },
            root: 'entries',
            idProperty: 'uuid',
            fields: ['uuid', {
                name: 'label',
                convert: function(v, r) {
                    var s = new Date(r.start_real * 1000).format('Y-m-d H:i') +
                            '  ' + (r.disp_title || '');
                    if (r.disp_extratext)
                        s += ' - ' + r.disp_extratext;
                    return r.channelname ? s + ' (' + r.channelname + ')' : s;
                }
            }]
        });

        var recording = new Ext.form.ComboBox({
            store: recStore,
            mode: 'local',
            valueField: 'uuid',
            displayField: 'label',
            triggerAction: 'all',
            forceSelection: true,
            width: 480,
            listWidth: 600,
            emptyText: _('Select a finished recording...'),
            tpl: '<tpl for="."><div class="x-combo-list-item">{label:htmlEncode}</div></tpl>',
            listeners: {
                /* search anywhere in the text */
                beforequery: function(qe) {
                    if (qe.query && !qe.forceAll) {
                        var re = new RegExp(Ext.escapeRe(qe.query), 'i');
                        re.length = qe.query.length; /* for minChars */
                        qe.query = re;
                        delete qe.combo.lastQuery;
                    }
                }
            }
        });

        var runButton = new Ext.Button({
            text: _('Run Comskip'),
            iconCls: 'wand',
            disabled: true,
            handler: function() {
                var uuid = recording.getValue();
                if (!uuid)
                    return error(_('Select a recording.'));
                api('run', { uuid: uuid }, function(r) {
                    selected = null;
                    status_update(r);
                    schedule(1000);
                });
            }
        });

        var jobStore = new Ext.data.JsonStore({
            root: 'jobs',
            fields: ['key', 'title', 'filename', 'state', 'automatic',
                     'created', 'started', 'stopped', 'result'],
            data: { jobs: [] }
        });

        function duration(v, meta, rec) {
            var s = rec.get('started'), e = rec.get('stopped');
            if (!s)
                return '';
            s = Math.max(0, (e || Math.floor(new Date().getTime() / 1000)) - s);
            return Math.floor(s / 60) + ':' + String.leftPad(s % 60, 2, '0');
        }

        var jobGrid = new Ext.grid.GridPanel({
            store: jobStore,
            height: 150,
            stripeRows: true,
            autoExpandColumn: 'comskip_title',
            viewConfig: { emptyText: _('Nothing was processed yet') },
            sm: new Ext.grid.RowSelectionModel({ singleSelect: true }),
            cm: new Ext.grid.ColumnModel({
                defaults: { sortable: false, menuDisabled: true },
                columns: [
                    { header: _('Queued at'), dataIndex: 'created', width: 110,
                      renderer: function(v) {
                          return new Date(v * 1000).format('Y-m-d H:i');
                      } },
                    { id: 'comskip_title', header: _('Recording'),
                      dataIndex: 'title',
                      renderer: function(v, meta, rec) {
                          return encode(v || rec.get('filename'));
                      } },
                    { header: _('Started by'), dataIndex: 'automatic', width: 80,
                      renderer: function(v) {
                          return v ? _('Recorder') : _('User');
                      } },
                    { header: _('Time'), dataIndex: 'started', width: 60,
                      align: 'right', renderer: duration },
                    { header: _('Status'), dataIndex: 'state', width: 220,
                      renderer: function(v, meta, rec) {
                          return '<span style="color: ' + (COLORS[v] || '#555') + '">' +
                              encode(rec.get('result') || STATES[v] || v) + '</span>';
                      } }
                ]
            }),
            listeners: {
                rowclick: function(g, row) {
                    selected = jobStore.getAt(row).get('key');
                    log_update();
                }
            }
        });

        var log = new Ext.form.TextArea({
            readOnly: true,
            height: 180,
            style: 'font-family: monospace; white-space: pre; overflow: auto; width: 99%'
        });

        function log_update() {
            var job = jobs[0];
            Ext.each(jobs, function(j) {
                if (j.key === selected)
                    job = j;
            });
            var text = job ? job.log.join('\n') : '';
            if (text === log.getValue())
                return;
            log.setValue(text);
            if (log.el)
                log.el.dom.scrollTop = log.el.dom.scrollHeight;
        }

        function jobs_update(list) {
            jobs = list;
            Ext.each(jobs, function(j) { j.key = j.uuid + '/' + j.created; });
            jobStore.loadData({ jobs: jobs });
            log_update();
        }

        /*
         * Polling, only when the tab is visible
         */

        function schedule(ms) {
            clearTimeout(timer);
            timer = active ? setTimeout(poll, ms) : null;
        }

        function busy() {
            for (var i = 0; i < jobs.length; i++)
                if (jobs[i].state === 'queued' || jobs[i].state === 'running')
                    return true;
            return false;
        }

        poll = function() {
            clearTimeout(timer);
            if (!active)
                return;
            if (!dpanel.el || !dpanel.el.isVisible(true))
                return schedule(3000);
            Ext.Ajax.request({
                url: 'api/comskip/load',
                params: { status: 1 },
                success: function(d) {
                    var r = decode(d);
                    if (r.success)
                        status_update(r);
                    schedule(busy() ? 2000 : 10000);
                },
                failure: function() { schedule(10000); }
            });
        };

        var form = new Ext.form.FormPanel({
            border: false,
            bodyStyle: 'padding: 10px; background: transparent',
            labelWidth: 200,
            width: 820,
            items: [banner, enabled, preset, {
                xtype: 'fieldset',
                title: _('Output and detection'),
                items: [outputGroup, methodGroup, minBreak, maxBreak, padding]
            }, {
                xtype: 'fieldset',
                title: _('System load'),
                items: [concurrent, nice]
            }, advanced, {
                xtype: 'fieldset',
                title: _('Run Comskip on a recording'),
                items: [{
                    xtype: 'compositefield',
                    hideLabel: true,
                    style: 'margin-bottom: 8px',
                    items: [recording, runButton, {
                        xtype: 'button',
                        iconCls: 'x-tbar-loading',
                        tooltip: _('Reload the list of recordings'),
                        handler: function() { recStore.load(); }
                    }]
                }, jobGrid, {
                    xtype: 'container',
                    style: 'margin-top: 8px',
                    items: [log]
                }]
            }]
        });

        mpanel = new Ext.Panel({
            border: false,
            autoScroll: true,
            tbar: [{
                text: _('Save'),
                iconCls: 'save',
                tooltip: _('Save the settings and comskip.ini'),
                handler: save
            }, {
                text: _('Undo'),
                iconCls: 'undo',
                tooltip: _('Revert the unsaved changes'),
                handler: load
            }],
            items: [form]
        });

        dpanel.add(mpanel);
        dpanel.doLayout(false, true);

        load();
        recStore.load();
        schedule(3000);
    }

    function leave() {
        active = false;
        clearTimeout(timer);
        timer = null;
    }

    var dpanel = new Ext.Panel({
        border: false,
        header: false,
        layout: 'fit',
        title: _('Comskip'),
        iconCls: 'film_edit'
    });

    /* keep the content (the unsaved changes) when the tab is switched */
    tvheadend.paneladd(panel, dpanel, index);
    tvheadend.panelreg(panel, dpanel, builder, leave);
};
