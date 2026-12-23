"""The builder app: makes so1.vpk from a disc image and, if there is any, larger art.

Usage:   python app\\app.py [--iso FILE --out FOLDER [--art FOLDER_OR_ZIP] [--no-files]]
Without parameters it opens the window. With them it builds without one and prints the log:
  --iso FILE      disc image of the USA version, plain .iso (required)
  --out FOLDER    where so1.vpk and so1/ go; made if it is not there (required)
  --art PATH      folder or .zip with the art; default: none. It has the folders of portraits/ in the repository
                  (dialogue_2x_sharp and so on, ui_2x), or portraits.bin and uiart.bin; also taken if they are
                  there: psp_2x/, launchicon.png, SAVEICON.PNG
  --no-files      leave out so1/, the 1 GB of game files for the memory card
Example: python\\python.exe app\\app.py --iso game.iso --out result --art my_art
The first build needs the internet: it downloads the compiler (VitaSDK, 105 MB).
Exit code 0 if the vpk was made, 1 if not.

Runs only from the packaged app (builder/package.py). What it reads and writes: see builder/core.py."""
import argparse, json, os, queue, sys, threading, traceback
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import core


def guide(out, files):
    return ('Next, on the Vita:\n'
            + ('1. Copy the folder "so1" to ux0:data/ on the memory card.\n' if files else '1. The game files must be in ux0:data/so1/ on the memory card.\n')
            + '2. Copy so1.vpk to the Vita and install it, for example with VitaShell.\n'
            'To update, install over the old version. Do not uninstall it: that deletes your saves.')


def command_line():
    a = argparse.ArgumentParser()
    a.add_argument('--iso', required=True); a.add_argument('--out', required=True)
    a.add_argument('--art'); a.add_argument('--no-files', action='store_true')
    a = a.parse_args(); last = ['']
    sys.stdout.reconfigure(errors='replace')       # folder names that the console cannot show
    def progress(f, text):
        if text != last[0]: last[0] = text; print('%3d%%  %s' % (f * 100, text), flush=True)
    try: core.Builder(a.iso, a.art, os.path.abspath(a.out), not a.no_files, progress, lambda t: print('      ' + t, flush=True)).build()
    except core.BuildError as e: print('Error: %s' % e); return 1
    print(guide(a.out, not a.no_files))
    return 0


def window():
    import ctypes, tkinter as tk
    from tkinter import ttk, filedialog, messagebox
    try: ctypes.windll.shcore.SetProcessDpiAwareness(1)
    except (AttributeError, OSError): pass
    ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID('so1-vita.builder')

    root = tk.Tk(); root.title('SO1 Vita Builder')
    icon = os.path.join(core.HOME, 'app', 'icon.png')
    if os.path.exists(icon): root.iconphoto(True, tk.PhotoImage(file=icon))
    px = lambda n: round(n * root.winfo_fpixels('1i') / 96)
    box = ttk.Frame(root, padding=px(18)); box.grid(sticky='nsew')
    root.columnconfigure(0, weight=1); root.rowconfigure(0, weight=1)
    box.columnconfigure(1, weight=1)
    ttk.Label(box, text='Star Ocean: First Departure for PS Vita', font=('Segoe UI Semibold', 14)).grid(columnspan=4, sticky='w')
    ttk.Label(box, text='Makes the Vita package from your own copy of the game (USA, ULUS-10374).\nThe first build downloads the compiler, VitaSDK, from GitHub (105 MB).').grid(columnspan=4, sticky='w', pady=(0, px(14)))

    iso, art, out, files = tk.StringVar(), tk.StringVar(), tk.StringVar(), tk.BooleanVar(value=True)
    status, events, state = tk.StringVar(value='Choose the disc image to begin.'), queue.Queue(), {'job': None, 'close': False}
    inputs = []

    def pick_iso():
        p = filedialog.askopenfilename(title='Disc image', filetypes=[('PSP disc image', '*.iso'), ('All files', '*.*')])
        if p:
            iso.set(os.path.normpath(p))
            if not out.get(): out.set(os.path.join(os.path.dirname(os.path.normpath(p)), 'SO1 Vita'))
    def pick_zip():
        p = filedialog.askopenfilename(title='Art', filetypes=[('Zip file', '*.zip')])
        if p: art.set(os.path.normpath(p))
    def pick_dir(var, title):
        p = filedialog.askdirectory(title=title)
        if p: var.set(os.path.normpath(p))

    def row(n, label, var, *buttons):
        ttk.Label(box, text=label).grid(row=n, column=0, sticky='w', padx=(0, px(10)), pady=px(4))
        e = ttk.Entry(box, textvariable=var); e.grid(row=n, column=1, columnspan=3 - len(buttons), sticky='ew', pady=px(4)); inputs.append(e)
        for i, (t, f) in enumerate(buttons):
            b = ttk.Button(box, text=t, command=f); b.grid(row=n, column=4 - len(buttons) + i, sticky='ew', padx=(px(6), 0)); inputs.append(b)
    row(2, 'Disc image (.iso)', iso, ('Browse...', pick_iso))
    row(3, 'Larger art (optional)', art, ('Folder...', lambda: pick_dir(art, 'Folder with the art')), ('Zip...', pick_zip))
    row(4, 'Save to', out, ('Browse...', lambda: pick_dir(out, 'Where to save the result')))
    c = ttk.Checkbutton(box, variable=files, text='Also extract the game files for the memory card (1 GB, needed the first time)')
    c.grid(row=5, column=1, columnspan=3, sticky='w', pady=px(4)); inputs.append(c)

    bar = ttk.Progressbar(box, maximum=1000); bar.grid(row=6, columnspan=4, sticky='ew', pady=(px(14), px(4)))
    ttk.Label(box, textvariable=status).grid(row=7, columnspan=4, sticky='w')
    text = tk.Text(box, height=11, width=88, wrap='word', state='disabled', font=('Consolas', 9), relief='solid', borderwidth=1, padx=px(6), pady=px(4))
    text.grid(row=8, columnspan=4, sticky='nsew', pady=px(10)); box.rowconfigure(8, weight=1)
    with open(os.path.join(core.HOME, 'build.json'), encoding='utf-8') as f: label = json.load(f)['label']
    ttk.Label(box, text=label, foreground='#707070').grid(row=9, columnspan=3, sticky='w')
    foot = ttk.Frame(box); foot.grid(row=9, columnspan=4, sticky='e')
    show = ttk.Button(foot, text='Open folder', command=lambda: os.startfile(out.get()), state='disabled'); show.grid(row=0, column=0, padx=px(6))
    go = ttk.Button(foot, text='Build', default='active'); go.grid(row=0, column=1)

    def write(t):
        text.configure(state='normal'); text.insert('end', t.rstrip() + '\n'); text.see('end'); text.configure(state='disabled')

    def start():
        p, o, a = (v.get().strip().strip('"') for v in (iso, out, art))
        for v, s in (iso, p), (out, o), (art, a): v.set(s)
        if not os.path.isfile(p): return messagebox.showwarning(root.title(), 'Choose the disc image (.iso) first.')
        if not o or not os.path.isabs(o): return messagebox.showwarning(root.title(), 'Choose where to save the result.')
        if a and not os.path.exists(a): return messagebox.showwarning(root.title(), 'The art was not found:\n' + a)
        if os.path.exists(os.path.join(o, 'so1.vpk')) and not messagebox.askokcancel(root.title(), 'Replace the so1.vpk that is already there?\n' + o): return
        text.configure(state='normal'); text.delete('1.0', 'end'); text.configure(state='disabled')
        for w in inputs: w.state(['disabled'])
        show.state(['disabled']); go.configure(text='Cancel', command=stop)
        job = state['job'] = core.Builder(p, a or None, o, files.get(), lambda f, t: events.put(('progress', f, t)), lambda t: events.put(('log', t)))
        def work():
            try: job.build(); events.put(('end', 'done', ''))
            except core.Cancelled: events.put(('end', 'cancelled', ''))
            except core.BuildError as e: events.put(('end', 'error', str(e)))
            except BaseException: events.put(('end', 'error', 'Unexpected problem:\n' + traceback.format_exc()))
        threading.Thread(target=work, daemon=True).start()

    def stop():
        go.state(['disabled']); status.set('Stopping...')
        threading.Thread(target=state['job'].cancel, daemon=True).start()

    def end(how, message):
        state['job'] = None
        if state['close']: return root.destroy()
        for w in inputs: w.state(['!disabled'])
        go.state(['!disabled']); go.configure(text='Build', command=start)
        if how == 'done':
            bar['value'] = 1000; status.set('Done: so1.vpk is ready.'); show.state(['!disabled']); write('\n' + guide(out.get(), files.get()))
        else:
            bar['value'] = 0; status.set('Cancelled.' if how == 'cancelled' else 'Not built.')
            if message: write('\n' + message); messagebox.showerror(root.title(), message)

    def poll():
        try:
            while True:
                e = events.get_nowait()
                if e[0] == 'log': write(e[1])
                elif e[0] == 'progress':
                    if state['job'] and not state['job'].stop.is_set(): bar['value'] = e[1] * 1000; status.set(e[2])
                else: end(*e[1:])
        except queue.Empty: pass
        except tk.TclError: return      # the window is gone
        root.after(100, poll)

    def close():
        if not state['job']: return root.destroy()
        if messagebox.askokcancel(root.title(), 'Stop building and close?'):
            if not state['job']: return root.destroy()
            state['close'] = True; stop()

    go.configure(command=start); root.protocol('WM_DELETE_WINDOW', close)
    root.update_idletasks(); root.minsize(root.winfo_reqwidth(), root.winfo_reqheight())
    poll(); root.mainloop()
    return 0


if __name__ == '__main__': sys.exit(command_line() if len(sys.argv) > 1 else window())
