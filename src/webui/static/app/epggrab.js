tvheadend.epggrab_rerun_button = function() {
    return {
        name: 'trigger',
        builder: function() {
            return new Ext.Toolbar.Button({
                text: _("Re-run Internal EPG Grabbers"),
                tooltip: _('Re-run all internal EPG grabbers to import EPG data now'),
                iconCls: 'find',
            });
        },
        callback: function(conf) {
            tvheadend.Ajax({
               url: 'api/epggrab/internal/rerun',
               params: { rerun: 1 },
            });
        }
    };
}

tvheadend.epggrab_base = function(panel, index) {

    var triggerButton = {
        name: 'trigger',
        builder: function() {
            return new Ext.Toolbar.Button({
                text: _("Trigger OTA EPG Grabber"),
                tooltip: _('Tune to the over-the-air EPG muxes to grab new events now'),
                iconCls: 'find',
            });
        },
        callback: function(conf) {
            tvheadend.Ajax({
               url: 'api/epggrab/ota/trigger',
               params: { trigger: 1 },
            });
        }
    };

    tvheadend.idnode_simple(panel, {
        url: 'api/epggrab/config',
        title: _('EPG Grabber'),
        iconCls: 'baseconf',
        comet: 'epggrab',
        tabIndex: index,
        width: 550,
        labelWidth: 200,
        tbar: [triggerButton, tvheadend.epggrab_rerun_button()]
    });

}

tvheadend.epggrab_map = function(panel, index) {

    tvheadend.idnode_grid(panel, {
        url: 'api/epggrab/channel',
        all: 1,
        titleS: _('EPG Grabber Channel'),
        titleP: _('EPG Grabber Channels'),
        iconCls: 'baseconf',
        tabIndex: index,
        uilevel: 'expert',
        del: true,
        sort: {
          field: 'name',
          direction: 'ASC'
        }
    });

    return panel;

}

tvheadend.epggrab_mod = function(panel, index) {

    var actions = new Ext.ux.grid.RowActions({
        id: 'status',
        header: '',
        width: 45,
        actions: [ { iconIndex: 'status' } ],
        destroy: function() { }
    });

    tvheadend.idnode_form_grid(panel, {
        tabIndex: index,
        uilevel: 'advanced',
        clazz: 'epggrab_mod',
        comet: 'epggrab_mod',
        titleS: _('EPG Grabber Module'),
        titleP: _('EPG Grabber Modules'),
        titleC: _('EPG Grabber Name'),
        iconCls: 'baseconf',
        key: 'uuid',
        val: 'title',
        fields: ['uuid', 'title', 'status'],
        list: { url: 'api/epggrab/module/list', params: { } },
        lcol: [actions],
        plugins: [actions],
        tbar: [tvheadend.epggrab_rerun_button()]
    });

};

tvheadend.epggrab_sources = function(panel, index) {

    var list = 'enabled,name,priority,kind,target,cron,timeout,comment,' +
               'match_tags,match_keys_epgid,match_keys_number,' +
               'match_keys_name,match_require_all,match_name_mode,' +
               'match_variants,dn_chnum,scrape_extra,scrape_onto_desc,' +
               'use_category_not_genre,postproc_cmd,postproc_timeout,' +
               'postproc_abort_on_fail';

    var runButton = {
        name: 'run',
        builder: function() {
            return new Ext.Toolbar.Button({
                text: _('Run Now'),
                tooltip: _('Fetch and import the EPG data from the selected sources now'),
                iconCls: 'find',
                disabled: true
            });
        },
        callback: function(conf, e, store, select) {
            var r = select.getSelections();
            if (r && r.length > 0) {
                var uuids = [];
                for (var i = 0; i < r.length; i++)
                    uuids.push(r[i].id);
                tvheadend.Ajax({
                    url: 'api/epggrab/source/run',
                    params: {
                        uuid: Ext.encode(uuids)
                    },
                    success: function(d) {
                        store.reload();
                    }
                });
            }
        }
    };

    function selected(s, abuttons) {
        abuttons.run.setDisabled(!s || s.length <= 0);
    }

    tvheadend.idnode_grid(panel, {
        url: 'api/epggrab/source',
        titleS: _('EPG Source'),
        titleP: _('EPG Sources'),
        iconCls: 'baseconf',
        tabIndex: index,
        comet: 'epggrab_xmltv_source',
        tbar: [runButton],
        columns: {
            enabled:     { width: 50 },
            name:        { width: 200 },
            priority:    { width: 70 },
            kind:        { width: 120 },
            target:      { width: 350 },
            last_run:    { width: 150 },
            last_status: { width: 400 },
            comment:     { width: 200 }
        },
        list: 'enabled,name,priority,kind,target,last_run,last_status,comment',
        add: {
            url: 'api/epggrab/source',
            params: { list: list },
            create: { }
        },
        del: true,
        edit: { params: { list: list + ',module,last_run,last_status' } },
        selected: selected,
        sort: {
          field: 'name',
          direction: 'ASC'
        }
    });

    return panel;

};

tvheadend.epggrab_enrichers = function(panel, index) {

    tvheadend.idnode_simple(panel, {
        url: 'api/epggrab/enricher',
        title: _('EPG Enrichers'),
        iconCls: 'baseconf',
        comet: 'epggrab_enricher',
        tabIndex: index,
        width: 600,
        labelWidth: 220
    });

};
