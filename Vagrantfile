# -*- mode: ruby -*-
# vi: set ft=ruby :

# All Vagrant configuration is done below. The "2" in Vagrant.configure
# configures the configuration version (we support older styles for
# backwards compatibility). Please don't change it unless you know what
# you're doing.
Vagrant.configure(2) do |config|
  # The most common configuration options are documented and commented below.
  # For a complete reference, please see the online documentation at
  # https://docs.vagrantup.com.

  # Every Vagrant development environment requires a box. You can search for
  # boxes at https://atlas.hashicorp.com/search.
  config.vm.box = "debian/trixie64"

  config.vm.synced_folder '.', '/vagrant', :disabled => false, type: "nfs", nfs_version: 4, nfs_udp: false

  # Disable automatic box update checking. If you disable this, then
  # boxes will only be checked for updates when the user runs
  # `vagrant box outdated`. This is not recommended.
  # config.vm.box_check_update = false

  # Create a forwarded port mapping which allows access to a specific port
  # within the machine from a port on the host machine. In the example below,
  # accessing "localhost:8080" will access port 80 on the guest machine.
  # config.vm.network "forwarded_port", guest: 80, host: 8080

  # Create a private network, which allows host-only access to the machine
  # using a specific IP.
  # config.vm.network "private_network", ip: "172.17.200.10"

  # Create a public network, which generally matched to bridged network.
  # Bridged networks make the machine appear as another physical device on
  # your network.
  # config.vm.network "public_network"

  # Share an additional folder to the guest VM. The first argument is
  # the path on the host to the actual folder. The second argument is
  # the path on the guest to mount the folder. And the optional third
  # argument is a set of non-required options.
  # config.vm.synced_folder "../data", "/vagrant_data"
  config.vm.synced_folder "../linux", "/kernel-src/linux", :disabled => false, type: "nfs", nfs_version: 4, nfs_udp: false
  config.vm.synced_folder "../../go", "/go", :disabled => false, type: "nfs", nfs_version: 4, nfs_udp: false
  config.vm.synced_folder "../xfstests-dev", "/xfstests", :disabled => false, type: "nfs", nfs_version: 4, nfs_udp: false
  # a place to store custom kernel packages to use later if the VM is destroyed
  config.vm.synced_folder "../vm-kernels", "/vm-kernels", :disabled => false, type: "nfs", nfs_version: 4, nfs_udp: false

  # Provider-specific configuration so you can fine-tune various
  # backing providers for Vagrant. These expose provider-specific options.
  # Example for VirtualBox:
  #
  #
  # View the documentation for the provider you are using for more
  # information on available options.

  config.vm.define 'std', primary: true do |std|
    std.vm.provider :libvirt do |lv|
      lv.memory = '4096'
      lv.cpus = 2
    end
  end

  config.vm.define 'perf', autostart: false do |perf|
    perf.vm.provider :libvirt do |lv|
      lv.memory = '16384'
      lv.cpus = 8
      # Dedicated perf disk (guest /dev/vdd). RAW, not qcow2 —
      # vagrant-libvirt defaults to qcow2 — and cache=none takes the
      # host page cache out of the data path (guest flushes go straight
      # through). This disk is the one the perf-vs-other-fs round mkfs's
      # each filesystem onto; vdb/vdc keep their default cache mode so
      # xfstests device behavior stays unchanged. Note: storage options
      # apply only when the domain/volume is CREATED — existing volumes
      # are not retro-fitted (see virsh detach/attach for live changes).
      lv.storage :file, :size => '64G', :type => 'raw', :cache => 'none'
    end
  end

  config.vm.provider :libvirt do |libvirt|
    libvirt.driver = 'kvm'
    libvirt.uri = 'qemu:///system'
    libvirt.storage_pool_name = 'images'
#    libvirt.memory = '4096'
#    libvirt.cpus = 2
    libvirt.cpu_mode = 'host-passthrough'
    libvirt.storage :file, :size => '64G'
    libvirt.storage :file, :size => '100G'
  end

  # Define a Vagrant Push strategy for pushing to Atlas. Other push strategies
  # such as FTP and Heroku are also available. See the documentation at
  # https://docs.vagrantup.com/v2/push/atlas.html for more information.
  # config.push.define "atlas" do |push|
  #   push.app = "YOUR_ATLAS_USERNAME/YOUR_APPLICATION_NAME"
  # end

  # Enable provisioning with a shell script. Additional provisioners such as
  # Puppet, Chef, Ansible, Salt, and Docker are also available. Please see the
  # documentation for more information about their specific syntax and use.
  config.vm.provision "shell", inline: <<-SHELL
    sudo apt-get update
    sudo DEBIAN_FRONTEND=noninteractive apt-get install git fakeroot linux-headers-amd64 hexedit hexer linux-source debhelper-compat libdw-dev zstd btrfs-progs jfsutils zstd -y
    # xfstests build + runtime deps (for the BrieFS xfstests integration).
    # dbench / thin-provisioning-tools / bc were missing from this list and
    # lost on every VM recreate (dbench cost generic/241 a NOTRUN twice:
    # the 10-26 7.3 round and the 12-05 gate) -- setup-vm.sh keeps the same
    # list for an already-provisioned box.
    sudo DEBIAN_FRONTEND=noninteractive apt-get install xfsprogs xfslibs-dev attr acl quota libgdbm-dev liburing-dev libcap-dev indent libaio-dev sqlite3 lvm2 parted gawk fuse3 fio dbench thin-provisioning-tools bc -y
    cd /usr/local && sudo tar -zxvf /go/targz/go.linux-amd64.tar.gz
    sudo ln -s /usr/local/go/bin/go /usr/local/bin/go
    sudo ln -s /usr/local/go/bin/gofmt /usr/local/bin/gofmt
  SHELL
end
