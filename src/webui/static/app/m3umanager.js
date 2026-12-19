/*
 * IPTV / M3U playlist manager
 *
 * Note: the playlists come from third parties, everything shown as HTML
 *       must be encoded.
 */

tvheadend.m3umanager = function(panel, index)
{
    var DEFAULT_FOLDER = '/config/list';
    var FOLDER_KEY = 'tvh-m3umanager-folder';
    var PAGE_SIZE = 100;
    /* the limit of the HTTP server for the request body */
    var MAX_POST = 16 * 1024 * 1024;

    var encode = Ext.util.Format.htmlEncode;
    var mpanel = null;

    /* The whole playlist; the channel grid shows only one page */
    var channels = [];
    var visible = [];
    var groupOn = {};
    var dirty = false;

    function folder_get() {
        try {
            return window.localStorage.getItem(FOLDER_KEY) || DEFAULT_FOLDER;
        } catch (e) {
            return DEFAULT_FOLDER;
        }
    }

    function folder_set(v) {
        try {
            window.localStorage.setItem(FOLDER_KEY, v);
        } catch (e) { }
    }

    function error(msg) {
        Ext.MessageBox.show({
            title: _('M3U Manager'),
            msg: encode(msg),
            buttons: Ext.Msg.OK,
            icon: Ext.MessageBox.ERROR
        });
    }

    /* Call the API, all problems are passed to the failure callback */
    function api(method, data, success, failure) {
        var body = Ext.encode(data);
        if (body.length > MAX_POST || new Blob([body]).size > MAX_POST)
            return error(_('The channel list or text is too large for one request (16 MB). ' +
                           'Exclude some groups, use the URL instead of the text or skip VOD.'));
        tvheadend.Ajax({
            url: 'api/m3umanager/' + method,
            jsonData: body,
            /* more than the server needs to give up a slow download */
            timeout: 300000,
            success: function(d) {
                var r;
                try {
                    r = Ext.decode(d.responseText);
                } catch (e) {
                    r = { error: _('Invalid response from the server') };
                }
                if (r.success)
                    success(r);
                else
                    (failure || function(r) { error(r.error); })(r);
            },
            failure: function(d) {
                var r = { error: d.statusText || _('The request failed') };
                (failure || function(r) { error(r.error); })(r);
            }
        });
    }

    function builder() {
        if (mpanel)
            return;

        /*
         * Existing playlists
         */

        var folder = new Ext.form.TextField({
            width: 220,
            value: folder_get(),
            listeners: {
                specialkey: function(f, e) {
                    if (e.getKey() === e.ENTER)
                        files_load();
                }
            }
        });

        var fileStore = new Ext.data.JsonStore({
            root: 'entries',
            fields: ['filename', 'size', 'mtime', 'channel_count', 'file_url'],
            data: { entries: [] }
        });

        var fileGrid = new Ext.grid.GridPanel({
            region: 'north',
            height: 190,
            split: true,
            title: _('Existing playlists'),
            store: fileStore,
            stripeRows: true,
            autoExpandColumn: 'm3um_filename',
            viewConfig: { emptyText: _('No playlists found') },
            sm: new Ext.grid.RowSelectionModel({ singleSelect: true }),
            cm: new Ext.grid.ColumnModel({
                defaults: { sortable: true },
                columns: [
                    { id: 'm3um_filename', header: _('Filename'),
                      dataIndex: 'filename', renderer: encode },
                    { header: _('Channels'), dataIndex: 'channel_count',
                      width: 75, align: 'right' },
                    { header: _('Size'), dataIndex: 'size', width: 65,
                      align: 'right', renderer: Ext.util.Format.fileSize },
                    { header: _('Modified'), dataIndex: 'mtime', width: 115,
                      renderer: function(v) {
                          return new Date(v * 1000).format('Y-m-d H:i');
                      } }
                ]
            }),
            listeners: {
                rowclick: function(g, row) {
                    var name = fileStore.getAt(row).get('filename');
                    guard(function() {
                        parse({ folder: folder.getValue(), filename: name }, name);
                    });
                }
            }
        });

        function files_load() {
            api('list', { folder: folder.getValue() }, function(r) {
                folder_set(r.folder);
                folder.setValue(r.folder);
                fileStore.loadData(r);
                if (!r.exists)
                    status_set(_('The folder does not exist yet, it will be created on save.'));
            });
        }

        /*
         * Source
         */

        var url = new Ext.form.TextField({
            fieldLabel: _('M3U URL'),
            anchor: '100%',
            emptyText: 'http://',
            listeners: {
                specialkey: function(f, e) {
                    if (e.getKey() === e.ENTER)
                        fetch();
                }
            }
        });

        var content = new Ext.form.TextArea({
            fieldLabel: _('or raw M3U text'),
            anchor: '100%',
            height: 50
        });

        var verify = new Ext.form.Checkbox({
            boxLabel: _('Verify the TLS certificate'),
            hideLabel: true
        });

        var liveOnly = new Ext.form.Checkbox({
            boxLabel: _('Live TV only (skip VOD)'),
            hideLabel: true
        });

        function fetch() {
            var u = url.getValue().trim(), c = content.getValue();
            if (!u && !c.trim())
                return error(_('Enter a playlist URL or paste the playlist text.'));
            if (u && c.trim())
                return error(_('Use either the URL or the text, not both.'));
            guard(function() {
                var p = u ? { url: u, ssl_peer_verify: verify.getValue() ? 1 : 0 }
                          : { content: c };
                p.live_only = liveOnly.getValue() ? 1 : 0;
                status_set(_('Loading the playlist, a large one may take a few minutes...'));
                parse(p);
            });
        }

        var sourcePanel = new Ext.form.FormPanel({
            region: 'north',
            height: 152,
            frame: true,
            labelWidth: 110,
            title: _('Add a playlist'),
            items: [url, content, {
                layout: 'hbox',
                items: [{
                    xtype: 'button',
                    text: _('Fetch & Parse'),
                    iconCls: 'find',
                    tooltip: _('Load the channels from the URL or from the text'),
                    handler: fetch
                }, {
                    xtype: 'container',
                    layout: 'form',
                    margins: '0 0 0 15',
                    width: 200,
                    items: [liveOnly]
                }, {
                    xtype: 'container',
                    layout: 'form',
                    margins: '0 0 0 15',
                    width: 220,
                    items: [verify]
                }]
            }]
        });

        /*
         * Groups
         */

        var groupStore = new Ext.data.JsonStore({
            root: 'groups',
            fields: ['name', 'count', 'on'],
            data: { groups: [] },
            listeners: {
                update: function(s, r, op) {
                    if (op !== Ext.data.Record.EDIT)
                        return;
                    groupOn[r.get('name')] = r.get('on');
                    dirty = true;
                    view_update();
                }
            }
        });

        function groups_set(on) {
            groupStore.suspendEvents();
            groupStore.each(function(r) {
                r.set('on', on);
                groupOn[r.get('name')] = on;
            });
            groupStore.resumeEvents();
            groupGrid.getView().refresh();
            dirty = channels.length > 0;
            view_update();
        }

        var groupGrid = new Ext.grid.GridPanel({
            region: 'center',
            title: _('Groups / Tags'),
            store: groupStore,
            stripeRows: true,
            autoExpandColumn: 'm3um_group',
            tbar: [{
                text: _('All'),
                tooltip: _('Include all groups'),
                handler: function() { groups_set(true); }
            }, {
                text: _('None'),
                tooltip: _('Exclude all groups'),
                handler: function() { groups_set(false); }
            }],
            cm: new Ext.grid.ColumnModel({
                defaults: { sortable: true },
                columns: [
                    { xtype: 'checkcolumn', header: _('Use'),
                      dataIndex: 'on', width: 40 },
                    { id: 'm3um_group', header: _('Group'), dataIndex: 'name',
                      renderer: function(v) {
                          return v ? encode(v) : '<i>' + _('(no group)') + '</i>';
                      } },
                    { header: _('Channels'), dataIndex: 'count',
                      width: 75, align: 'right' }
                ]
            })
        });

        /*
         * Channels
         */

        function included(c) {
            return c.on && groupOn[c.group || ''];
        }

        var chProxy = new Ext.data.MemoryProxy({});
        chProxy.doRequest = function(action, rs, params, reader, callback, scope, arg) {
            var start = (params && params.start) || 0;
            callback.call(scope, reader.readRecords({
                total: visible.length,
                channels: visible.slice(start, start + PAGE_SIZE)
            }), arg, true);
        };

        var chStore = new Ext.data.Store({
            proxy: chProxy,
            reader: new Ext.data.JsonReader({
                root: 'channels',
                totalProperty: 'total',
                fields: ['idx', 'on', 'chno', 'name', 'group', 'tvg_id',
                         'epg_name', 'url']
            }),
            listeners: {
                update: function(s, r, op) {
                    if (op !== Ext.data.Record.EDIT)
                        return;
                    var c = channels[r.get('idx')];
                    c.on = r.get('on');
                    c.chno = String(r.get('chno'));
                    c.name = r.get('name');
                    epg_set(c, r.get('tvg_id'));
                    dirty = true;
                    status_count();
                }
            }
        });

        /*
         * EPG ID editor: a channel of the EPG grabbers or any text
         */

        var epgPicked = null;

        /* The logo from the playlist is kept, the one from EPG follows the ID */
        function epg_assign(c, id, name, icon) {
            c.tvg_id = id;
            c.epg_name = name;
            if (!c.tvg_logo || c.tvg_logo === c.epg_logo)
                c.tvg_logo = c.epg_logo = icon || '';
        }

        function epg_set(c, id) {
            id = String(id || '').trim();
            if (id === (c.tvg_id || ''))
                return;
            if (epgPicked && epgPicked.id === id)
                epg_assign(c, id, epgPicked.name, epgPicked.icon);
            else
                epg_assign(c, id, '', '');
        }

        var epgCombo = new Ext.form.ComboBox({
            store: new Ext.data.JsonStore({
                url: 'api/m3umanager/epg_channels',
                root: 'entries',
                totalProperty: 'total',
                fields: ['id', 'name', 'icon', 'module']
            }),
            mode: 'remote',
            queryParam: 'query',
            minChars: 1,
            queryDelay: 300,
            pageSize: 50,
            valueField: 'id',
            displayField: 'id',
            triggerAction: 'all',
            editable: true,
            forceSelection: false,
            /* Enter must keep the typed text, not the first found channel */
            autoSelect: false,
            selectOnFocus: true,
            listWidth: 420,
            listEmptyText: _('No EPG grabber channel found, the typed ID will be used'),
            tpl: new Ext.XTemplate(
                '<tpl for="."><div class="x-combo-list-item" ext:qtip="{[this.enc(values.module)]}">',
                '<b>{name:htmlEncode}</b> &nbsp; {id:htmlEncode}</div></tpl>',
                {
                    /* a quick tip decodes the attribute and shows it as HTML */
                    enc: function(v) { return encode(encode(v)); }
                }
            ),
            listeners: {
                select: function(f, r) {
                    epgPicked = { id: r.get('id'), name: r.get('name'),
                                  icon: r.get('icon') };
                }
            }
        });

        function automatch() {
            chGrid.stopEditing();
            var blank = [], used = [];
            Ext.each(channels, function(c) {
                if (included(c))
                    (c.tvg_id ? used : blank).push(c);
            });
            if (!blank.length && !used.length)
                return error(_('No channels are included.'));
            if (!used.length)
                return automatch_run(blank);
            Ext.MessageBox.show({
                title: _('Auto-Match EPG'),
                msg: String.format(_('{0} channels already have an EPG ID. Match them again, too?'),
                                   used.length),
                buttons: Ext.Msg.YESNOCANCEL,
                icon: Ext.MessageBox.QUESTION,
                fn: function(btn) {
                    if (btn === 'yes')
                        automatch_run(blank.concat(used));
                    else if (btn === 'no')
                        automatch_run(blank);
                }
            });
        }

        function automatch_run(list) {
            var all = channels;
            if (!list.length)
                return status_set(_('All included channels have an EPG ID.'));
            status_set(_('Matching the EPG channels...'));
            api('automatch_epg', {
                overwrite: 1,
                channels: list.map(function(c) {
                    return { idx: c.idx, name: c.name || '', group: c.group || '',
                             tvg_logo: c.tvg_logo && c.tvg_logo !== c.epg_logo ? '1' : '' };
                })
            }, function(r) {
                if (all !== channels)
                    return; /* another playlist was loaded */
                chGrid.stopEditing();
                Ext.each(r.matches, function(m) {
                    epg_assign(channels[m.idx], m.tvg_id, m.epg_name, m.tvg_logo);
                });
                if (r.matched)
                    dirty = true;
                chStore.reload();
                status_set(String.format(
                    _('EPG matched for {0} of {1} channels ({2} by a similar name, check them).'),
                    r.matched, r.total, r.fuzzy));
            }, function(r) {
                status_set('');
                error(r.error);
            });
        }

        var startNumber = new Ext.form.NumberField({
            width: 60,
            allowDecimals: false,
            allowNegative: false,
            minValue: 1,
            maxValue: 999999999
        });

        var search = new Ext.form.TextField({
            width: 140,
            emptyText: _('Search channel...'),
            enableKeyEvents: true,
            listeners: {
                keyup: {
                    fn: function() { view_update(); },
                    buffer: 300
                }
            }
        });

        var paging = new Ext.PagingToolbar({
            store: chStore,
            pageSize: PAGE_SIZE,
            displayInfo: true,
            displayMsg: _('Channels {0} - {1} of {2}'),
            emptyMsg: _('No channels to display')
        });

        var chGrid = new Ext.grid.EditorGridPanel({
            region: 'center',
            title: _('Channels'),
            store: chStore,
            stripeRows: true,
            clicksToEdit: 1,
            autoExpandColumn: 'm3um_url',
            tbar: [
                _('Starting channel number') + ':', ' ', startNumber, {
                    text: _('Auto-number'),
                    iconCls: 'list',
                    tooltip: _('Number all included channels from the starting channel number'),
                    handler: renumber
                }, {
                    text: _('Clear numbers'),
                    iconCls: 'undo',
                    handler: function() {
                        chGrid.stopEditing();
                        Ext.each(channels, function(c) { c.chno = ''; });
                        dirty = channels.length > 0;
                        chStore.reload();
                    }
                }, '-', {
                    text: _('Auto-Match EPG'),
                    iconCls: 'find',
                    tooltip: _('Find the EPG ID (and the missing logo) of the included channels ' +
                               'by name in the loaded EPG grabber channels'),
                    handler: automatch
                }, '->', search
            ],
            bbar: paging,
            cm: new Ext.grid.ColumnModel({
                /* the store contains only one page, do not sort it */
                defaults: { sortable: false, menuDisabled: true },
                columns: [
                    { xtype: 'checkcolumn', header: _('Use'),
                      dataIndex: 'on', width: 40 },
                    { header: _('Number'), dataIndex: 'chno', width: 70,
                      align: 'right', renderer: encode,
                      editor: new Ext.form.TextField({
                          maskRe: /[0-9.]/,
                          regex: /^([0-9]{1,9}(\.[0-9]{1,9})?)?$/,
                          regexText: _('Use a number like 101 or 101.1'),
                          selectOnFocus: true
                      }) },
                    { header: _('Name'), dataIndex: 'name', width: 220,
                      renderer: encode,
                      editor: new Ext.form.TextField({ selectOnFocus: true }) },
                    { header: _('Group'), dataIndex: 'group', width: 130,
                      renderer: encode },
                    { header: _('EPG ID'), dataIndex: 'tvg_id', width: 160,
                      renderer: function(v, meta, r) {
                          if (r.get('epg_name'))
                              meta.attr = 'title="' + encode(r.get('epg_name')) + '"';
                          return encode(v);
                      },
                      editor: epgCombo },
                    { id: 'm3um_url', header: _('URL'), dataIndex: 'url',
                      renderer: encode }
                ]
            })
        });

        function renumber() {
            chGrid.stopEditing();
            var n = startNumber.getValue();
            if (!startNumber.isValid() || !n)
                return error(_('Enter the starting channel number.'));
            Ext.each(channels, function(c) {
                if (included(c))
                    c.chno = String(n++);
            });
            dirty = channels.length > 0;
            chStore.reload();
        }

        /* Apply the group selection and the search text */
        function view_update() {
            var s = search.getValue().toLowerCase();
            chGrid.stopEditing();
            visible = [];
            for (var i = 0; i < channels.length; i++) {
                var c = channels[i];
                if (groupOn[c.group || ''] &&
                    (!s || (c.name || '').toLowerCase().indexOf(s) >= 0))
                    visible.push(c);
            }
            chStore.load({ params: { start: 0, limit: PAGE_SIZE } });
            status_count();
        }

        function status_count() {
            var n = 0;
            for (var i = 0; i < channels.length; i++)
                if (included(channels[i]))
                    n++;
            chGrid.setTitle(String.format(_('Channels ({0} of {1} included)'),
                                          n, channels.length));
        }

        /* Ask before the unsaved changes are lost */
        function guard(fcn) {
            chGrid.stopEditing();
            if (!dirty)
                return fcn();
            Ext.MessageBox.confirm(_('M3U Manager'),
                _('The current channel list has unsaved changes. Discard them?'),
                function(btn) {
                    if (btn === 'yes')
                        fcn();
                });
        }

        function parse(params, name) {
            api('parse', params, function(r) {
                channels = r.channels;
                groupOn = {};
                Ext.each(channels, function(c, i) {
                    c.idx = i;
                    c.on = true;
                    c.chno = c.chno || '';
                });
                Ext.each(r.groups, function(g) {
                    g.on = true;
                    groupOn[g.name] = true;
                });
                groupStore.loadData(r);
                search.setValue('');
                if (r.pipe_template) {
                    template.setValue(r.pipe_template);
                    custom.setValue(r.custom_pattern || '');
                    template_changed();
                }
                otaEpg.setValue(!!r.ota_epg);
                if (name)
                    filename.setValue(name);
                saved.setValue('');
                dirty = !name;
                view_update();

                var msg = String.format(_('Loaded {0} channels in {1} groups.'),
                                        r.total, r.groups.length);
                if (r.unsupported)
                    msg += ' ' + String.format(
                        _('{0} entries with an unsupported URL were skipped.'),
                        r.unsupported);
                if (r.vod)
                    msg += ' ' + String.format(
                        _('{0} VOD entries were skipped.'), r.vod);
                if (r.blocked)
                    msg += ' ' + String.format(
                        _('{0} pipe:// or file:// entries from the remote playlist were blocked.'),
                        r.blocked);
                status_set(msg);
            }, function(r) {
                status_set('');
                error(r.error);
            });
        }

        /*
         * Output
         */

        var template = new Ext.form.ComboBox({
            fieldLabel: _('Pipe template'),
            width: 260,
            store: new Ext.data.ArrayStore({
                fields: ['key', 'val'],
                data: [
                    ['raw', _('Raw HTTP (no pipe)')],
                    ['ffmpeg_copy', _('FFmpeg Copy (remux)')],
                    ['ffmpeg_vaapi', _('FFmpeg QSV/VAAPI (transcode to H.264)')],
                    ['streamlink', _('Streamlink')],
                    ['custom', _('Custom')]
                ]
            }),
            mode: 'local',
            valueField: 'key',
            displayField: 'val',
            triggerAction: 'all',
            editable: false,
            forceSelection: true,
            value: 'ffmpeg_copy',
            listeners: { select: template_changed }
        });

        var custom = new Ext.form.TextField({
            fieldLabel: _('Custom pattern'),
            anchor: '100%',
            disabled: true,
            emptyText: 'pipe:///usr/bin/ffmpeg -i {url} -c copy -f mpegts pipe:1'
        });

        function template_changed() {
            custom.setDisabled(template.getValue() !== 'custom');
        }

        var otaEpg = new Ext.form.Checkbox({
            fieldLabel: _('OTA EPG scan'),
            boxLabel: _('Allow (not recommended: the scan opens the streams and ' +
                        'uses up the connection limit of the provider)')
        });

        var filename = new Ext.form.TextField({
            fieldLabel: _('Output filename'),
            width: 260,
            emptyText: 'playlist.m3u'
        });

        var saved = new Ext.form.TextField({
            fieldLabel: _('Saved as'),
            anchor: '100%',
            readOnly: true,
            selectOnFocus: true,
            emptyText: _('The file:// URL for the IPTV Automatic Network will be shown here')
        });

        var statusText = new Ext.form.DisplayField({
            hideLabel: true,
            htmlEncode: true,
            value: ''
        });

        function status_set(msg) {
            statusText.setValue(msg);
        }

        function save(overwrite) {
            chGrid.stopEditing();
            var name = filename.getValue().trim();
            if (!name)
                return error(_('Enter the output filename.'));
            if (!/\.m3u8?$/i.test(name)) {
                name += '.m3u';
                filename.setValue(name);
            }
            if (template.getValue() === 'custom' &&
                custom.getValue().indexOf('{url}') < 0)
                return error(_('The custom pattern must contain {url}.'));
            if (!startNumber.isValid())
                return error(_('Invalid starting channel number.'));

            var list = [];
            Ext.each(channels, function(c) {
                if (!included(c))
                    return;
                var o = {};
                Ext.each(['name', 'group', 'tvg_id', 'tvg_logo', 'chno',
                          'url', 'headers', 'attrs'], function(k) {
                    if (c[k])
                        o[k] = c[k];
                });
                list.push(o);
            });
            if (!list.length)
                return error(_('No channels are included.'));

            api('save', {
                folder: folder.getValue(),
                filename: name,
                pipe_template: template.getValue(),
                custom_pattern: custom.getValue(),
                start_chno: startNumber.getValue() || 0,
                ota_epg: otaEpg.getValue() ? 1 : 0,
                overwrite: overwrite ? 1 : 0,
                channels: list
            }, function(r) {
                dirty = false;
                saved.setValue(r.file_url);
                var msg = String.format(_('Saved {0} channels to {1}.'),
                                        r.channel_count, r.path);
                if (r.untouched)
                    msg += ' ' + String.format(
                        _('{0} entries were kept as they are (the template does not apply).'),
                        r.untouched);
                if (r.warning)
                    msg += ' ' + _('Warning') + ': ' + r.warning;
                status_set(msg);
                files_load();
            }, function(r) {
                if (!r.exists)
                    return error(r.error);
                Ext.MessageBox.confirm(_('M3U Manager'),
                    encode(r.error) + '<br>' + _('Do you want to overwrite it?'),
                    function(btn) {
                        if (btn === 'yes')
                            save(true);
                    });
            });
        }

        var outputPanel = new Ext.form.FormPanel({
            region: 'south',
            height: 222,
            frame: true,
            labelWidth: 110,
            title: _('Output'),
            items: [template, custom, otaEpg, filename, {
                xtype: 'button',
                text: _('Save Pipe M3U'),
                iconCls: 'save',
                style: 'margin: 0 0 5px 115px',
                tooltip: _('Write the included channels to the playlist folder. ' +
                           'Missing numbers are assigned from the starting channel number.'),
                handler: function() { save(false); }
            }, saved, statusText]
        });

        mpanel = new Ext.Panel({
            layout: 'border',
            border: false,
            tbar: [
                _('Playlist folder') + ':', ' ', folder, {
                    text: _('Refresh'),
                    iconCls: 'x-tbar-loading',
                    tooltip: _('Reload the list of playlists'),
                    handler: files_load
                }
            ],
            items: [{
                region: 'west',
                width: 400,
                split: true,
                border: false,
                layout: 'border',
                items: [fileGrid, groupGrid]
            }, {
                region: 'center',
                border: false,
                layout: 'border',
                items: [sourcePanel, chGrid, outputPanel]
            }]
        });

        dpanel.add(mpanel);
        dpanel.doLayout(false, true);

        files_load();
    }

    var dpanel = new Ext.Panel({
        border: false,
        header: false,
        layout: 'fit',
        title: _('M3U Manager'),
        iconCls: 'list'
    });

    /* keep the content (the unsaved work) when the tab is switched */
    tvheadend.paneladd(panel, dpanel, index);
    tvheadend.panelreg(panel, dpanel, builder, Ext.emptyFn);
};
