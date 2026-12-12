/* A socket peer exercises the actual dialog hit targets and emitted commands. */
static bool edit_fixture_click(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, const char *label) {
    umber_frame frame;
    if (!mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &frame)) return false;
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *h = &ui->dlg.hits[i];
        if (h->kind == MZT_DHIT_NONE || strcmp(h->label, label)) continue;
        return mzt_dialogs_handle_pointer_down(ui, h->rect.x + h->rect.width / 2,
                                               h->rect.y + h->rect.height / 2, ipc, NULL);
    }
    fprintf(stderr, "Playlist editor is missing %s\n", label);
    return false;
}

static bool smoke_playlist_edit(mzt_renderer *rnd) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    char wire[16384];
    const char *draft = "\"ok\":true,\"id\":\"saved\",\"title\":\"Mix\",\"diff_token\":\"basis\","
        "\"complete\":true,\"collection_kind\":\"finite\",\"items\":[{\"title\":\"Same\"},{\"title\":\"Same\"}],"
        "\"hunks\":[{\"id\":7,\"kind\":\"move\",\"title\":\"Same\",\"from\":1,\"to\":0,\"selected\":true},"
        "{\"id\":11,\"kind\":\"add\",\"title\":\"Same\",\"to\":2,\"recommendation\":true},"
        "{\"id\":13,\"kind\":\"add\",\"title\":\"Same\",\"to\":3,\"recommendation\":true}]";
    const char *local = "observed-diff", *remote = "queue-playlist-remote";
    const char *stage = "handshake";
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    mzt_ui_set_demo_mode(ui, true);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);
    stage = "local selection";
    mzt_dialogs_open_observed_edit(ui, "saved", ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"action\":\"read\"") || !strstr(wire, "\"id\":\"saved\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, local), draft) ||
        !edit_fixture_click(ui, ipc, rnd, "Commit selected locally")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"hunk_ids\":[7]") || !strstr(wire, "\"diff_token\":\"basis\"") || strstr(wire, remote) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, local), draft)) goto done;

    stage = "duplicate move";
    if (!edit_fixture_click(ui, ipc, rnd, "Edit tracks") || !edit_fixture_click(ui, ipc, rnd, "Up")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"action\":\"move\"") || !strstr(wire, "\"index\":1,\"to\":0") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, local), draft) ||
        !edit_fixture_click(ui, ipc, rnd, "Review changes")) goto done;

    stage = "remote selection";
    if (!edit_fixture_click(ui, ipc, rnd, "Include recommendations") ||
        !edit_fixture_click(ui, ipc, rnd, "Recommendation   add #3   Same") ||
        !edit_fixture_click(ui, ipc, rnd, "Review upstream...")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"observed_id\":\"saved\"") || strstr(wire, "\"confirmed\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
            "\"ok\":true,\"queue_revision\":4,\"destinations\":[{\"extension\":\"fixture\",\"connection\":\"one\",\"label\":\"Account\"}]") ||
        !edit_fixture_click(ui, ipc, rnd, "Extension account 1")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    stage = "revision-free destination";
    if (!strstr(wire, "\"action\":\"list\"") || !strstr(wire, "\"expected_queue_revision\":4") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
            "\"ok\":true,\"playlists\":[{\"id\":\"target\",\"title\":\"Summer\"}]") ||
        !edit_fixture_click(ui, ipc, rnd, "Remote playlist 1")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    stage = "remote review";
    if (!strstr(wire, "\"action\":\"review\"") || !strstr(wire, "\"mode\":\"add\"") ||
        !strstr(wire, "\"hunk_ids\":[7,13]") || strstr(wire, "\"confirmed\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
            "\"ok\":true,\"title\":\"Summer\",\"remote_playlist\":\"target\",\"remote_revision\":\"v1\",\"queue_revision\":4,"
            "\"ordering\":\"newest-first\",\"mode\":\"add\",\"can_switch_manual\":true,\"can_readd\":true") ||
        !edit_fixture_click(ui, ipc, rnd, "Preview: Switch to Manual")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    stage = "conversion requires separate review";
    if (!strstr(wire, "\"mode\":\"switch-manual\"") || strstr(wire, "\"confirmed\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
            "\"ok\":true,\"title\":\"Summer\",\"remote_playlist\":\"target\",\"remote_revision\":\"v1\",\"queue_revision\":4,"
            "\"mode\":\"switch-manual\",\"can_commit\":true,\"review_id\":\"switch\",\"can_readd\":true") ||
        !edit_fixture_click(ui, ipc, rnd, "Preview: Rebuild newest tracks")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    stage = "re-add confirmation";
    if (!strstr(wire, "\"mode\":\"readd\"") || strstr(wire, "\"confirmed\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
            "\"ok\":true,\"title\":\"Summer\",\"remote_playlist\":\"target\",\"remote_revision\":\"v1\",\"queue_revision\":4,"
            "\"mode\":\"readd\",\"can_commit\":true,\"review_id\":\"review\",\"readded\":1,\"confirmation_required\":true,"
            "\"affected\":[{\"title\":\"Same\",\"added_at_ms\":1700000000000}]") ||
        !edit_fixture_click(ui, ipc, rnd, "Continue to date loss confirmation...")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, remote) || !edit_fixture_click(ui, ipc, rnd, "Re-add and lose original dates")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    stage = "one-use commit";
    if (!strstr(wire, "\"action\":\"commit\"") || !strstr(wire, "\"review_id\":\"review\"") ||
        !strstr(wire, "\"confirmed\":true") || !strstr(wire, "\"confirm_readd\":true") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, remote),
                     "\"ok\":false,\"error\":\"playlist_edit_uncertain\"")) goto done;
    umber_frame frame;
    if (!mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &frame)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, remote)) goto done;

    stage = "Queue entry and keyboard selection";
    mzt_dialogs_close(ui, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ipc_fetch_status(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "status"),
            "\"ok\":true,\"queue_observed_id\":\"saved\",\"queue_source\":{\"name\":\"Mix\"}") ||
        !mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &frame)) goto done;
    gishur_box button;
    if (mzt_find_box(&ui->last_gframe, ID_CHK_LIVE_MIRROR, &button) ||
        !mzt_find_box(&ui->last_gframe, ID_BTN_QUEUE_DIFF, &button)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, button.x + 8, button.y + 8, 1);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"id\":\"saved\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, local),
            "\"ok\":true,\"id\":\"saved\",\"title\":\"Mix\",\"linked\":true,\"diff_token\":\"queue-basis\","
            "\"complete\":true,\"hunks\":[{\"id\":31,\"kind\":\"add\",\"to\":0,\"recommendation\":true}]") ||
        !mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &frame)) goto done;
    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    if (!edit_fixture_click(ui, ipc, rnd, "Commit selected locally")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"hunk_ids\":[31]") || !strstr(wire, "\"diff_token\":\"queue-basis\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, local),
                     "\"ok\":false,\"error\":\"stale-precondition\"") ||
        !mzt_ui_build_frame(ui, 1280, 720, mzt_ipc_get_state(ipc), rnd, &frame)) goto done;
    for (int i = 0; i < ui->dlg.hit_count; ++i)
        if (!strcmp(ui->dlg.hits[i].label, "Commit selected locally")) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "Playlist editor failed at %s\n", stage);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    return ok;
}
